#include "spu.h"

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

// ps1_docs/cdr/cdromformat.md, Pos/neg Tables. SPU-ADPCM supports five
// filters; values above four are clamped to the last entry.
static const s32 SPU_ADPCM_POS[5] = {0, 60, 115, 98, 122};
static const s32 SPU_ADPCM_NEG[5] = {0, 0, -52, -55, -60};

constexpr u32 SPU_VOICE_BANK_SIZE = 16;
constexpr u32 SPU_CD_BLOCK_CHUNK_FRAMES = 64;
constexpr s32 SPU_SAMPLE_MAX = 0x7FFF;
constexpr s32 SPU_SAMPLE_MIN = -0x8000;
constexpr u32 SPU_VOLUME_SHIFT = 15;

// Envelope and sweep generator limits. ps1_docs/spu/soundprocessingunitspu.md,
// Volume and ADSR Generator.
constexpr s32 SPU_ENV_MAX = 0x7FFF;
constexpr s32 SPU_ENV_MIN = -0x8000;
constexpr u32 SPU_ENV_EXP_THRESHOLD = 0x6000u;
constexpr u32 SPU_ENV_COUNTER_BIT = 0x8000u;
constexpr u32 SPU_ENV_COUNTER_MASK = 0x7FFFu;
constexpr u32 SPU_ENV_NEVER_SHIFT = 0x1Fu;
constexpr u32 SPU_ENV_MAX_SHIFT = 26u;

constexpr u16 SPU_SWEEP_MODE_BIT = 0x8000u;
constexpr u16 SPU_SWEEP_EXPONENTIAL_BIT = 0x4000u;
constexpr u16 SPU_SWEEP_DECREASING_BIT = 0x2000u;
constexpr u16 SPU_SWEEP_NEGATIVE_BIT = 0x1000u;
constexpr u32 SPU_SWEEP_SHIFT_SHIFT = 2;
constexpr u32 SPU_SWEEP_SHIFT_MASK = 0x1Fu;
constexpr u32 SPU_SWEEP_STEP_MASK = 0x03u;

// ADPCM blocks are 16 bytes (shift/filter header plus 14 data bytes) and
// decode to 28 samples. ps1_docs/spu/soundprocessingunitspu.md, BRR/SPU-ADPCM.
constexpr u32 SPU_ADPCM_BLOCK_BYTES = 16;
constexpr u32 SPU_ADPCM_BLOCK_SAMPLES = 28;
constexpr u32 SPU_ADPCM_FILTER_MAX = 4;
constexpr u32 SPU_ADPCM_NIBBLE_MASK = 0x0Fu;
constexpr u32 SPU_ADPCM_FILTER_SHIFT = 4;
constexpr u32 SPU_ADPCM_FILTER_MASK = 0x07u;
constexpr u32 SPU_ADDRESS_UNIT_BYTES = 8;

// Pitch and Gaussian interpolation fields.
// ps1_docs/spu/soundprocessingunitspu.md, ADPCM Pitch and 4-Point Gaussian
// Interpolation.
constexpr u32 SPU_PITCH_MAX = 0x3FFF;
constexpr u32 SPU_PITCH_COUNTER_SHIFT = 12;
constexpr u32 SPU_PITCH_COUNTER_MASK = 0x0FFF;
constexpr u32 SPU_INTERP_INDEX_SHIFT = 4;
constexpr u32 SPU_INTERP_INDEX_MASK = 0xFF;

constexpr u32 SPU_NOISE_LFSR_MASK = 0xFFFFu;
constexpr u32 SPU_NOISE_PERIOD_CYCLES = 0x20000u;
constexpr u32 SPU_NOISE_MAX_SHIFT = 16u;
constexpr u32 SPU_NOISE_STEP_BASE = 4u;

// ps1_docs/spu/soundprocessingunitspu.md, 4-Point Gaussian Interpolation.
// The table is normalized to 255/256 and must be kept literal.
static constexpr s16 SPU_GAUSS[512] = {
    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
    -1,    -1,    -1,    -1,    -1,    0,     0,     0,     0,     0,     0,
    0,     1,     1,     1,     1,     2,     2,     2,     3,     3,     3,
    4,     4,     5,     5,     6,     7,     7,     8,     9,     9,     10,
    11,    12,    13,    14,    15,    16,    17,    18,    19,    21,    22,
    24,    25,    27,    28,    30,    32,    33,    35,    37,    39,    41,
    44,    46,    48,    51,    53,    56,    58,    61,    64,    67,    70,
    73,    77,    80,    84,    87,    91,    95,    99,    103,   107,   111,
    116,   120,   125,   130,   135,   140,   145,   150,   156,   161,   167,
    173,   179,   186,   192,   199,   205,   212,   219,   227,   234,   242,
    250,   257,   266,   274,   283,   291,   300,   309,   319,   328,   338,
    348,   358,   369,   379,   390,   401,   412,   424,   436,   448,   460,
    473,   485,   498,   512,   525,   539,   553,   567,   582,   597,   612,
    627,   643,   659,   675,   692,   708,   726,   743,   761,   779,   797,
    816,   835,   854,   874,   894,   914,   935,   956,   977,   999,   1020,
    1043,  1066,  1089,  1112,  1136,  1160,  1184,  1209,  1234,  1260,  1286,
    1312,  1339,  1366,  1394,  1422,  1450,  1479,  1508,  1537,  1567,  1598,
    1628,  1660,  1691,  1723,  1756,  1789,  1822,  1856,  1890,  1924,  1959,
    1995,  2031,  2067,  2104,  2141,  2179,  2217,  2256,  2295,  2334,  2374,
    2415,  2456,  2497,  2539,  2582,  2624,  2668,  2712,  2756,  2801,  2846,
    2892,  2938,  2985,  3032,  3079,  3128,  3176,  3225,  3275,  3325,  3376,
    3427,  3479,  3531,  3584,  3637,  3691,  3745,  3799,  3855,  3910,  3967,
    4023,  4081,  4138,  4197,  4255,  4315,  4374,  4435,  4495,  4557,  4619,
    4681,  4744,  4807,  4871,  4935,  5000,  5065,  5131,  5197,  5264,  5332,
    5399,  5468,  5536,  5606,  5676,  5746,  5817,  5888,  5959,  6032,  6104,
    6177,  6251,  6325,  6400,  6475,  6550,  6626,  6702,  6779,  6856,  6934,
    7012,  7091,  7170,  7249,  7329,  7409,  7490,  7571,  7653,  7735,  7817,
    7900,  7983,  8066,  8150,  8234,  8319,  8404,  8489,  8575,  8661,  8748,
    8834,  8922,  9009,  9097,  9185,  9273,  9362,  9451,  9541,  9630,  9720,
    9811,  9901,  9992,  10083, 10174, 10266, 10358, 10450, 10542, 10635, 10727,
    10820, 10913, 11007, 11100, 11194, 11288, 11382, 11476, 11571, 11665, 11760,
    11855, 11950, 12045, 12140, 12236, 12331, 12427, 12522, 12618, 12714, 12809,
    12905, 13001, 13097, 13193, 13289, 13385, 13481, 13577, 13673, 13769, 13865,
    13961, 14056, 14152, 14248, 14343, 14439, 14534, 14630, 14725, 14820, 14915,
    15010, 15104, 15199, 15293, 15387, 15481, 15575, 15669, 15762, 15855, 15948,
    16041, 16133, 16226, 16317, 16409, 16500, 16592, 16682, 16773, 16863, 16953,
    17042, 17131, 17220, 17308, 17396, 17484, 17571, 17658, 17744, 17830, 17916,
    18001, 18086, 18170, 18254, 18337, 18420, 18502, 18584, 18665, 18746, 18826,
    18905, 18985, 19063, 19141, 19219, 19295, 19372, 19447, 19522, 19597, 19671,
    19744, 19816, 19888, 19959, 20030, 20100, 20169, 20238, 20306, 20373, 20439,
    20505, 20570, 20634, 20698, 20760, 20822, 20884, 20944, 21004, 21063, 21121,
    21178, 21235, 21290, 21345, 21399, 21452, 21505, 21556, 21607, 21657, 21706,
    21754, 21801, 21848, 21893, 21938, 21982, 22025, 22066, 22107, 22148, 22187,
    22225, 22262, 22299, 22334, 22369, 22402, 22435, 22467, 22498, 22527, 22556,
    22584, 22611, 22637, 22662, 22686, 22709, 22731, 22752, 22772, 22791, 22809,
    22826, 22842, 22857, 22872, 22885, 22897, 22908, 22918, 22927, 22935, 22942,
    22948, 22953, 22957, 22960, 22962, 22963,
};

// Contiguous coefficient row for one interpolation phase. The history order is
// oldest to newest, matching the four taps above.
struct SpuGaussTable {
  s16 rows[256][4];
  constexpr SpuGaussTable() : rows{} {
    for (u32 i = 0; i < 256; i++) {
      rows[i][0] = SPU_GAUSS[0xFFu - i];
      rows[i][1] = SPU_GAUSS[0x1FFu - i];
      rows[i][2] = SPU_GAUSS[0x100u + i];
      rows[i][3] = SPU_GAUSS[i];
    }
  }
};
static constexpr SpuGaussTable SPU_GAUSS4{};

static u32 voice_index(u32 offset) { return offset / SPU_VOICE_REG_SIZE; }

static u32 voice_sub_offset(u32 offset) {
  return (offset & (SPU_VOICE_REG_SIZE - 1)) >> 1;
}

// Direct volume mode stores half the volume in bits 0-14, so shifting once
// gives the -8000h..+7FFEh range the mixer uses.
// ps1_docs/spu/soundprocessingunitspu.md, VOLL.
static s16 direct_volume(u16 value) { return (s16)(value << 1); }

static SLOP_FORCEINLINE s16 clamp_s16(s64 value) {
  if (value > SPU_SAMPLE_MAX) {
    return (s16)SPU_SAMPLE_MAX;
  }
  if (value < SPU_SAMPLE_MIN) {
    return (s16)SPU_SAMPLE_MIN;
  }
  return (s16)value;
}

// ps1_docs/spu/soundprocessingunitspu.md, Volume and ADSR Generator. Shift,
// step, mode and direction are latched when a phase begins; the level-dependent
// parts of the exponential rule follow the current level, which only changes
// when the counter steps. env_step/env_inc hold the effective per-sample
// values; the latched base values live in the hot array and are only read when
// the envelope level changes.
static void voice_env_refresh(Spu* spu, SpuVoice* voice, u32 index) {
  s32 step = spu->voice_hot[index].env_base_step;
  u32 inc = spu->voice_hot[index].env_base_inc;
  if (voice->env_exponential && !voice->env_decreasing &&
      voice->env_level > SPU_ENV_EXP_THRESHOLD) {
    if (voice->env_shift < 10u) {
      step /= 4;
    } else if (voice->env_shift >= 11u) {
      inc /= 4;
    } else {
      step /= 2;
      inc /= 2;
    }
  } else if (voice->env_exponential && voice->env_decreasing) {
    step = (step * (s32)voice->env_level) / 0x8000;
  }
  if (!voice->env_never_steps && inc < 1u) {
    inc = 1u;
  }
  voice->env_step = step;
  voice->env_inc = inc;
}

struct SpuEnvRates {
  s32 step;
  u32 inc;
};

static SpuEnvRates env_rates(u32 shift, u32 step_value, bool decreasing) {
  s32 step = 7 - (s32)step_value;
  if (decreasing) {
    step = ~step;
  }
  step <<= (shift >= 11u ? 0u : 11u - shift) & 0x1Fu;
  u32 inc = 0x8000u >> (shift > 11u ? shift - 11u : 0u);
  return {step, inc};
}

static void voice_env_begin(Spu* spu, SpuVoice* voice, u32 index,
                            SpuEnvPhase phase) {
  u32 shift = 0;
  u32 step_value = 0;
  bool exponential = false;
  bool decreasing = false;

  switch (phase) {
  case SpuEnvPhase::Attack:
    exponential = voice->adsr1_attack_exp != 0;
    shift = (u32)voice->adsr1_attack_shift;
    step_value = (u32)voice->adsr1_attack_step;
    decreasing = false;
    break;
  case SpuEnvPhase::Decay:
    exponential = true;
    shift = (u32)voice->adsr1_decay_shift;
    step_value = 0;
    decreasing = true;
    break;
  case SpuEnvPhase::Sustain:
    exponential = voice->adsr2_sustain_exp != 0;
    decreasing = voice->adsr2_sustain_dec != 0;
    shift = (u32)voice->adsr2_sustain_shift;
    step_value = (u32)voice->adsr2_sustain_step;
    break;
  case SpuEnvPhase::Release:
    exponential = voice->adsr2_release_exp != 0;
    shift = (u32)voice->adsr2_release_shift;
    step_value = 0;
    decreasing = true;
    break;
  case SpuEnvPhase::Off:
  default:
    voice->env_phase = SpuEnvPhase::Off;
    voice->env_step = 0;
    voice->env_inc = 0;
    voice->env_never_steps = false;
    spu->voice_hot[index].env_base_step = 0;
    spu->voice_hot[index].env_base_inc = 0;
    return;
  }

  // ps1_docs/spu/soundprocessingunitspu.md: an all-ones rate never steps and
  // never saturates. Test the unclamped field before the shift is clamped for
  // the step/counter math: 7Fh for attack/sustain, 1Fh for decay/release.
  bool never = shift == SPU_ENV_NEVER_SHIFT &&
               (phase == SpuEnvPhase::Decay || phase == SpuEnvPhase::Release ||
                step_value == 3u);

  // Shift values above 26 behave inconsistently on hardware; clamping keeps
  // the envelope monotonic and the counter moving.
  if (shift > SPU_ENV_MAX_SHIFT) {
    shift = SPU_ENV_MAX_SHIFT;
  }

  SpuEnvRates rates = env_rates(shift, step_value, decreasing);
  if (!never && rates.inc == 0u) {
    rates.inc = 1u;
  }

  voice->env_phase = phase;
  voice->env_shift = shift;
  voice->env_exponential = exponential;
  voice->env_decreasing = decreasing;
  voice->env_never_steps = never;
  voice->env_counter = 0;
  spu->voice_hot[index].env_base_step = rates.step;
  spu->voice_hot[index].env_base_inc = never ? 0u : rates.inc;
  voice_env_refresh(spu, voice, index);
}

static u32 voice_sustain_level(SpuVoice const* voice) {
  u32 level = ((u32)voice->adsr1_sustain_level + 1u) * 0x800u;
  return level > (u32)SPU_ENV_MAX ? (u32)SPU_ENV_MAX : level;
}

static s32 clamp_env_level(s32 level, bool decreasing) {
  if (!decreasing) {
    if (level > SPU_ENV_MAX) {
      return SPU_ENV_MAX;
    }
    if (level < SPU_ENV_MIN) {
      return SPU_ENV_MIN;
    }
    return level;
  }
  return level < 0 ? 0 : level;
}

static SLOP_FORCEINLINE void spu_deactivate_voice(Spu* spu, u32 index) {
  spu->active_mask &= ~(1u << index);
}

static SLOP_FORCEINLINE void voice_env_step(Spu* spu, SpuVoice* voice,
                                            u32 index) {
  s32 level = clamp_env_level((s32)voice->env_level + voice->env_step,
                              voice->env_decreasing);
  voice->env_level = (u16)level;
  voice_env_refresh(spu, voice, index);

  switch (voice->env_phase) {
  case SpuEnvPhase::Attack:
    if (level >= SPU_ENV_MAX) {
      voice->env_level = (u16)SPU_ENV_MAX;
      voice_env_begin(spu, voice, index, SpuEnvPhase::Decay);
    }
    break;
  case SpuEnvPhase::Decay:
    if (level <= (s32)voice_sustain_level(voice)) {
      voice_env_begin(spu, voice, index, SpuEnvPhase::Sustain);
    }
    break;
  case SpuEnvPhase::Release:
    if (level <= 0) {
      voice->env_level = 0;
      voice->env_phase = SpuEnvPhase::Off;
      voice->playing = false;
      spu_deactivate_voice(spu, index);
    }
    break;
  case SpuEnvPhase::Sustain:
  case SpuEnvPhase::Off:
  default:
    break;
  }
}

static SLOP_FORCEINLINE void voice_env_tick(Spu* spu, SpuVoice* voice,
                                            u32 index) {
  DCHECK(voice->env_phase != SpuEnvPhase::Off);
  voice->env_counter += voice->env_inc;
  if ((voice->env_counter & SPU_ENV_COUNTER_BIT) == 0) {
    return;
  }
  voice->env_counter &= SPU_ENV_COUNTER_MASK;
  voice_env_step(spu, voice, index);
}

static void spu_drain_fifo(Spu* spu) {
  if (spu->fifo_count == 0) {
    return;
  }
  u8 bytes[SPU_FIFO_HALFWORDS * 2];
  u32 const byte_count = spu->fifo_count * 2u;
  for (u32 i = 0; i < spu->fifo_count; i++) {
    bytes[i * 2] = (u8)(spu->fifo[i] & 0xFFu);
    bytes[i * 2 + 1] = (u8)(spu->fifo[i] >> 8);
  }
  u32 const addr = spu->transfer_current & SPU_RAM_MASK;
  u32 first = byte_count;
  if (addr + first > SPU_RAM_SIZE) {
    first = SPU_RAM_SIZE - addr;
  }
  mem_copy(spu->ram + addr, bytes, (iz)first);
  if (byte_count > first) {
    mem_copy(spu->ram, bytes + first, (iz)(byte_count - first));
  }
  spu->transfer_current = (addr + byte_count) & SPU_RAM_MASK;
  spu->fifo_count = 0;
  if (spu->control_irq_enable != 0) {
    spu->irq = true;
  }
}

void spu_init(Spu* spu, u8* ram, SpuAudioSink* sink) {
  CHECK(spu);
  CHECK(ram);
  spu->ram = ram;
  spu->sink = sink;
  spu_reset(spu);
}

void spu_reset(Spu* spu) {
  DCHECK(spu);

  mem_zero(spu->ram, (iz)SPU_RAM_SIZE);
  mem_zero(spu->regs, (iz)sizeof(spu->regs));
  mem_zero(spu->voice, (iz)sizeof(spu->voice));
  mem_zero(spu->voice_hot, (iz)sizeof(spu->voice_hot));
  mem_zero(spu->fifo, (iz)sizeof(spu->fifo));

  spu->cycle_accum = 0;
  spu->control = 0;
  spu->status = 0;
  spu->transfer_busy = false;
  spu->irq = false;
  spu->irq_line = false;
  spu->transfer_address = 0;
  spu->transfer_current = 0;
  spu->fifo_count = 0;

  // The LFSR never enters FFFFh; 1 keeps it out of the all-zero fixed point.
  spu->noise_lfsr = 1;
  spu->noise_sample = 0;
  spu->noise_counter = 0;
  spu->noise_divisor = 1;
  spu->pmon_mask = 0;
  spu->noise_mask = 0;

  spu->stage_frames = 0;
  spu->active_mask = 0;
  spu->pending_mask = 0;
  spu->sweep_mask = 0;
}

SpuTransferMode spu_transfer_mode(Spu const* spu) {
  return (SpuTransferMode)((spu->status & SPU_CNT_MODE_MASK) >>
                           SPU_CNT_MODE_SHIFT);
}

bool spu_irq_level(Spu const* spu) {
  DCHECK(spu);
  return spu->irq && spu->control_irq_enable != 0;
}

u32 spu_transfer_read_word(Spu* spu) {
  u32 addr = spu->transfer_current & SPU_RAM_MASK;
  u32 value;
  if (addr <= SPU_RAM_SIZE - (u32)sizeof(u32)) {
    u8 const* bytes = spu->ram + addr;
    value = (u32)bytes[0] | ((u32)bytes[1] << 8) | ((u32)bytes[2] << 16) |
            ((u32)bytes[3] << 24);
  } else {
    value = (u32)spu->ram[addr] |
            ((u32)spu->ram[(addr + 1u) & SPU_RAM_MASK] << 8) |
            ((u32)spu->ram[(addr + 2u) & SPU_RAM_MASK] << 16) |
            ((u32)spu->ram[(addr + 3u) & SPU_RAM_MASK] << 24);
  }
  spu->transfer_current =
      (spu->transfer_current + (u32)sizeof(u32)) & SPU_RAM_MASK;
  return value;
}

void spu_transfer_write_word(Spu* spu, u32 value) {
  u32 addr = spu->transfer_current & SPU_RAM_MASK;
  if (addr <= SPU_RAM_SIZE - (u32)sizeof(u32)) {
    u8* bytes = spu->ram + addr;
    bytes[0] = (u8)(value & 0xFFu);
    bytes[1] = (u8)((value >> 8) & 0xFFu);
    bytes[2] = (u8)((value >> 16) & 0xFFu);
    bytes[3] = (u8)((value >> 24) & 0xFFu);
  } else {
    spu->ram[addr] = (u8)(value & 0xFFu);
    spu->ram[(addr + 1u) & SPU_RAM_MASK] = (u8)((value >> 8) & 0xFFu);
    spu->ram[(addr + 2u) & SPU_RAM_MASK] = (u8)((value >> 16) & 0xFFu);
    spu->ram[(addr + 3u) & SPU_RAM_MASK] = (u8)((value >> 24) & 0xFFu);
  }
  spu->transfer_current =
      (spu->transfer_current + (u32)sizeof(u32)) & SPU_RAM_MASK;
}

static u32 spu_transfer_run_words(u32 addr, u32 words) {
  u32 run = (SPU_RAM_SIZE - addr) / (u32)sizeof(u32);
  return run > words ? words : run;
}

void spu_transfer_read_words(Spu* spu, u32* out, u32 words) {
  DCHECK(spu);
  DCHECK(out);
  while (words > 0) {
    u32 addr = spu->transfer_current & SPU_RAM_MASK;
    if ((addr & 3u) != 0) {
      *out++ = spu_transfer_read_word(spu);
      words--;
      continue;
    }
    u32 run = spu_transfer_run_words(addr, words);
    mem_copy(out, spu->ram + addr, (iz)run * (iz)sizeof(u32));
    out += run;
    words -= run;
    spu->transfer_current = (addr + run * 4u) & SPU_RAM_MASK;
  }
}

void spu_transfer_write_words(Spu* spu, u32 const* in, u32 words) {
  DCHECK(spu);
  DCHECK(in);
  while (words > 0) {
    u32 addr = spu->transfer_current & SPU_RAM_MASK;
    if ((addr & 3u) != 0) {
      spu_transfer_write_word(spu, *in++);
      words--;
      continue;
    }
    u32 run = spu_transfer_run_words(addr, words);
    mem_copy(spu->ram + addr, in, (iz)run * (iz)sizeof(u32));
    in += run;
    words -= run;
    spu->transfer_current = (addr + run * 4u) & SPU_RAM_MASK;
  }
}

void spu_flush(Spu* spu) {
  if (spu->stage_frames == 0) {
    return;
  }
  if (spu->sink && spu->sink->push) {
    spu->sink->push(spu->sink->ctx, spu->stage, spu->stage_frames);
  }
  spu->stage_frames = 0;
}

// --- Playback ---------------------------------------------------------------

#if defined(_M_X64) || defined(__SSE2__)
static SLOP_FORCEINLINE __m128i filter0_scale(__m128i nibbles, u32 shift,
                                              __m128i scale) {
  __m128i signed_nib = _mm_srai_epi16(_mm_slli_epi16(nibbles, 12), 12);
  if (shift <= 12u) {
    return _mm_mullo_epi16(signed_nib, scale);
  }
  return _mm_sra_epi16(_mm_slli_epi16(signed_nib, 12),
                       _mm_cvtsi32_si128((s32)shift));
}

// Filter 0 has no adaptive state, so every sample is just the signed 4-bit
// nibble scaled by 2^12 >> shift. Shifts up to 12 use an exact 16-bit multiply;
// larger shifts use a signed arithmetic shift of the reconstructed word.
static SLOP_FORCEINLINE void voice_decode_filter0(SpuVoice* voice, u32 shift) {
  __m128i const zero = _mm_setzero_si128();
  __m128i const mask = _mm_set1_epi16(0x000F);
  __m128i const scale =
      _mm_set1_epi16((s16)(4096u >> (shift <= 12u ? shift : 0u)));
  __m128i block = _mm_loadu_si128((__m128i const*)voice->block);
  __m128i bytes = _mm_srli_si128(block, 2);

  __m128i b0 = _mm_unpacklo_epi8(bytes, zero);
  __m128i l0 = _mm_and_si128(b0, mask);
  __m128i h0 = _mm_and_si128(_mm_srli_epi16(b0, 4), mask);
  l0 = filter0_scale(l0, shift, scale);
  h0 = filter0_scale(h0, shift, scale);
  _mm_storeu_si128((__m128i*)(voice->decoded + 0), _mm_unpacklo_epi16(l0, h0));
  _mm_storeu_si128((__m128i*)(voice->decoded + 8), _mm_unpackhi_epi16(l0, h0));

  __m128i b1 = _mm_unpackhi_epi8(bytes, zero);
  __m128i l1 = _mm_and_si128(b1, mask);
  __m128i h1 = _mm_and_si128(_mm_srli_epi16(b1, 4), mask);
  l1 = filter0_scale(l1, shift, scale);
  h1 = filter0_scale(h1, shift, scale);
  _mm_storeu_si128((__m128i*)(voice->decoded + 16), _mm_unpacklo_epi16(l1, h1));
  __m128i tail = _mm_unpackhi_epi16(l1, h1);
  _mm_storel_epi64((__m128i*)(voice->decoded + 24), tail);

  voice->adpcm_older = voice->decoded[26];
  voice->adpcm_old = voice->decoded[27];
}
#endif

static SLOP_FORCEINLINE s16 adpcm_decode_sample(s32 nibble_sample, s32* older,
                                                s32* old, s32 f0, s32 f1) {
  s32 sample = nibble_sample + ((*old * f0 + *older * f1 + 32) >> 6);
  s16 decoded = clamp_s16(sample);
  *older = *old;
  *old = decoded;
  return decoded;
}

// Copies and decodes the 16-byte block at the voice's current address.
// ps1_docs/spu/soundprocessingunitspu.md, Sample Data (BRR/SPU-ADPCM).
static void voice_fetch_block(Spu* spu, SpuVoice* voice) {
  u32 address = voice->address & SPU_RAM_MASK;
  if (spu->control_irq_enable != 0) {
    u32 irqa = (u32)spu->regs[SPU_OFFSET_IRQA >> 1] * SPU_ADDRESS_UNIT_BYTES;
    if (address == irqa) {
      spu->irq = true;
    }
  }
  if (address + SPU_ADPCM_BLOCK_BYTES <= SPU_RAM_SIZE) {
    mem_copy(voice->block, spu->ram + address, SPU_ADPCM_BLOCK_BYTES);
  } else {
    for (u32 i = 0; i < SPU_ADPCM_BLOCK_BYTES; i++) {
      voice->block[i] = spu->ram[(address + i) & SPU_RAM_MASK];
    }
  }

  u32 shift = voice->block[0] & SPU_ADPCM_NIBBLE_MASK;
  u32 filter =
      (voice->block[0] >> SPU_ADPCM_FILTER_SHIFT) & SPU_ADPCM_FILTER_MASK;
  if (filter > SPU_ADPCM_FILTER_MAX) {
    filter = SPU_ADPCM_FILTER_MAX;
  }
  s32 f0 = SPU_ADPCM_POS[filter];
  s32 f1 = SPU_ADPCM_NEG[filter];

  voice->block_flags = voice->block[1];
  if ((voice->block_flags & SPU_ADPCM_LOOP_START) != 0 &&
      !voice->loop_override) {
    voice->repeat_address = (u16)(address / SPU_ADDRESS_UNIT_BYTES);
  }

#if defined(_M_X64) || defined(__SSE2__)
  if (filter == 0) {
    voice_decode_filter0(voice, shift);
  } else
#endif
  {
    s32 older = voice->adpcm_older;
    s32 old = voice->adpcm_old;
    u8 const* bytes = voice->block + 2;
    s16 const* nibble_samples = SPU_NIBBLE.values[shift];
    for (u32 i = 0; i < 7; i++) {
      u32 const b0 = bytes[i * 2];
      u32 const b1 = bytes[i * 2 + 1];
      voice->decoded[i * 4 + 0] =
          adpcm_decode_sample((s32)nibble_samples[b0 & SPU_ADPCM_NIBBLE_MASK],
                              &older, &old, f0, f1);
      voice->decoded[i * 4 + 1] =
          adpcm_decode_sample((s32)nibble_samples[b0 >> SPU_ADPCM_FILTER_SHIFT],
                              &older, &old, f0, f1);
      voice->decoded[i * 4 + 2] =
          adpcm_decode_sample((s32)nibble_samples[b1 & SPU_ADPCM_NIBBLE_MASK],
                              &older, &old, f0, f1);
      voice->decoded[i * 4 + 3] =
          adpcm_decode_sample((s32)nibble_samples[b1 >> SPU_ADPCM_FILTER_SHIFT],
                              &older, &old, f0, f1);
    }
    voice->adpcm_older = (s16)older;
    voice->adpcm_old = (s16)old;
  }

  voice->address = (address + SPU_ADPCM_BLOCK_BYTES) & SPU_RAM_MASK;
  voice->block_sample = 0;
  voice->block_loaded = true;
}

// Applies loop flags after the last sample of a block has been consumed.
static void voice_end_block(Spu* spu, SpuVoice* voice) {
  bool loop_end = (voice->block_flags & SPU_ADPCM_LOOP_END) != 0;
  if (loop_end) {
    voice->endx = true;
    voice->address = (u32)voice->repeat_address * SPU_ADDRESS_UNIT_BYTES;
    if ((voice->block_flags & SPU_ADPCM_LOOP_REPEAT) == 0) {
      // Code 1: end and mute. The envelope drops to zero and the voice
      // stays silent from here on.
      voice->env_phase = SpuEnvPhase::Release;
      voice->env_level = 0;
      voice->playing = false;
      spu_deactivate_voice(spu, (u32)(voice - spu->voice));
    }
  }
  voice->block_loaded = false;
}

static SLOP_FORCEINLINE s16 voice_next_sample(Spu* spu, SpuVoice* voice) {
  if (!voice->block_loaded) {
    voice_fetch_block(spu, voice);
  }
  s16 sample = voice->decoded[voice->block_sample++];
  if (voice->block_sample >= SPU_ADPCM_BLOCK_SAMPLES) {
    voice_end_block(spu, voice);
  }
  return sample;
}

static SLOP_FORCEINLINE s16 gauss_interpolate(s16 h0, s16 h1, s16 h2, s16 h3,
                                              u32 index) {
  s16 const* c = SPU_GAUSS4.rows[index];
  s32 out = 0;
  out += ((s32)c[0] * (s32)h0) >> SPU_VOLUME_SHIFT;
  out += ((s32)c[1] * (s32)h1) >> SPU_VOLUME_SHIFT;
  out += ((s32)c[2] * (s32)h2) >> SPU_VOLUME_SHIFT;
  out += ((s32)c[3] * (s32)h3) >> SPU_VOLUME_SHIFT;
  return clamp_s16(out);
}

static void voice_key_on(Spu* spu, SpuVoice* voice, u32 index) {
  voice->address = (u32)voice->start_address * SPU_ADDRESS_UNIT_BYTES;
  voice->counter = 0;
  voice->block_loaded = false;
  voice->block_sample = 0;
  voice->block_flags = 0;
  voice->adpcm_old = 0;
  voice->adpcm_older = 0;
  mem_zero(voice->history, (iz)sizeof(voice->history));
  voice->endx = false;
  voice->loop_override = false;
  voice->out = 0;

  voice->env_level = 0;
  voice->playing = true;
  voice_env_begin(spu, voice, index, SpuEnvPhase::Attack);
}

// Advances a sweep volume by one 44.1 kHz frame.
// ps1_docs/spu/soundprocessingunitspu.md, Sweep Volume Mode: the step and
// counter follow the same rules as an ADSR phase.
static SLOP_FORCEINLINE void voice_sweep_tick(SpuSweep* sweep, s16* level) {
  if (!sweep->active) {
    return;
  }
  s32 step = sweep->step;
  u32 inc = sweep->inc;
  if (sweep->exponential) {
    if (step > 0 && *level > (s32)SPU_ENV_EXP_THRESHOLD) {
      if (sweep->shift < 10u) {
        step /= 4;
      } else if (sweep->shift >= 11u) {
        inc /= 4;
      } else {
        step /= 2;
        inc /= 2;
      }
      if (sweep->inc != 0u && inc < 1u) {
        inc = 1u;
      }
    } else if (step < 0) {
      step = (step * (s32)*level) / 0x8000;
    }
  }
  sweep->counter += inc;
  if ((sweep->counter & SPU_ENV_COUNTER_BIT) == 0) {
    return;
  }
  sweep->counter &= SPU_ENV_COUNTER_MASK;

  s32 value = (s32)*level + step;
  if (step > 0) {
    if (sweep->negative) {
      // Phase inverted, decreasing: approach zero and stop there.
      *level = value < 0 ? (s16)value : 0;
    } else {
      *level = clamp_s16(value);
    }
  } else if (sweep->negative) {
    // Phase inverted, increasing: pass through zero and stop at -8000h.
    *level = value > SPU_ENV_MIN ? (s16)value : (s16)SPU_ENV_MIN;
  } else if (value < 0) {
    *level = 0;
  } else {
    *level = (s16)value;
  }
}

// Advances the pitch counter and interpolates the envelope-scaled sample.
// ps1_docs/spu/soundprocessingunitspu.md, ADPCM Pitch.
static SLOP_FORCEINLINE s16 voice_output(Spu* spu, SpuVoice* voice, u32 step) {
  if (step > SPU_PITCH_MAX) {
    step = SPU_PITCH_MAX;
  }

  voice->counter += step;
  u32 advance = voice->counter >> SPU_PITCH_COUNTER_SHIFT;
  voice->counter &= SPU_PITCH_COUNTER_MASK;

  s16 h0 = voice->history[0];
  s16 h1 = voice->history[1];
  s16 h2 = voice->history[2];
  s16 h3 = voice->history[3];
  if (advance == 1) {
    h0 = h1;
    h1 = h2;
    h2 = h3;
    h3 = voice_next_sample(spu, voice);
  } else if (advance != 0) {
    for (u32 i = 0; i < advance; i++) {
      h0 = h1;
      h1 = h2;
      h2 = h3;
      h3 = voice_next_sample(spu, voice);
      if (!voice->playing) {
        break;
      }
    }
  }
  if (advance != 0) {
    voice->history[0] = h0;
    voice->history[1] = h1;
    voice->history[2] = h2;
    voice->history[3] = h3;
  }

  s32 sample = gauss_interpolate(h0, h1, h2, h3,
                                 (voice->counter >> SPU_INTERP_INDEX_SHIFT) &
                                     SPU_INTERP_INDEX_MASK);
  return clamp_s16((sample * (s32)voice->env_level) >> SPU_VOLUME_SHIFT);
}

// Advances one voice by one 44.1 kHz frame and returns its envelope-scaled
// sample.
static SLOP_FORCEINLINE s16 voice_finish_tick(Spu* spu, SpuVoice* voice,
                                              u32 index, bool noise, bool sweep,
                                              bool pmon, s16 noise_sample) {
  if (!voice->playing) {
    return 0;
  }
  if (sweep) {
    voice_sweep_tick(&voice->sweep_left, &voice->volume_left);
    voice_sweep_tick(&voice->sweep_right, &voice->volume_right);
  }

  // Noise voices replace the decoded sample with the shared generator level.
  if (noise) {
    return clamp_s16(((s32)noise_sample * (s32)voice->env_level) >>
                     SPU_VOLUME_SHIFT);
  }

  u32 step = voice->pitch_reg;
  if (pmon) {
    // Factor = previous voice output + 8000h, range 0000h..FFFFh.
    s32 factor = (s32)spu->voice[index - 1u].out + 0x8000;
    s32 scaled = ((s32)(s16)voice->pitch_reg * factor) >> SPU_VOLUME_SHIFT;
    step = (u32)scaled & 0xFFFFu;
  }
  return voice_output(spu, voice, step);
}

static SLOP_FORCEINLINE s16 voice_tick(Spu* spu, SpuVoice* voice, u32 index,
                                       bool noise, bool sweep, bool pmon,
                                       s16 noise_sample) {
  voice_env_tick(spu, voice, index);
  return voice_finish_tick(spu, voice, index, noise, sweep, pmon, noise_sample);
}

// Fast path when no voice uses pitch modulation, noise, or volume sweep.
static SLOP_FORCEINLINE s16 voice_tick_plain(Spu* spu, SpuVoice* voice,
                                             u32 index) {
  voice_env_tick(spu, voice, index);
  if (!voice->playing) {
    return 0;
  }
  return voice_output(spu, voice, voice->pitch_reg);
}

static bool spu_voices_plain(Spu const* spu) {
  return (spu->pmon_mask & ~1u) == 0 && spu->noise_mask == 0 &&
         spu->sweep_mask == 0;
}

static bool spu_voices_enabled(Spu const* spu) {
  return spu->control_enable != 0 && spu->control_unmute != 0;
}

static s64 spu_scale_main_volume(s64 mix, s32 volume) {
  return (mix * volume) >> SPU_VOLUME_SHIFT;
}

static void spu_mix_cd(s16 cd_left, s16 cd_right, s32 vol_left, s32 vol_right,
                       bool enabled, s64* mix_left, s64* mix_right) {
  if (!enabled) {
    return;
  }
  *mix_left += ((s32)cd_left * vol_left) >> SPU_VOLUME_SHIFT;
  *mix_right += ((s32)cd_right * vol_right) >> SPU_VOLUME_SHIFT;
}

static void spu_push_frame(Spu* spu, s64 left, s64 right) {
  spu->stage[spu->stage_frames * 2] = clamp_s16(left);
  spu->stage[spu->stage_frames * 2 + 1] = clamp_s16(right);
  spu->stage_frames++;
  if (spu->stage_frames >= SPU_STAGE_FRAMES) {
    spu_flush(spu);
  }
}

// Idle sample ticks mix only silence. Skip the per-voice/CD path and fill the
// staging block in one shot while keeping the same push/flush cadence.
static void spu_push_silence_frames(Spu* spu, u32 frames) {
  while (frames > 0) {
    u32 const space = SPU_STAGE_FRAMES - spu->stage_frames;
    u32 const take = frames < space ? frames : space;
    mem_zero(&spu->stage[spu->stage_frames * 2],
             (iz)take * 2 * (iz)sizeof(s16));
    spu->stage_frames += take;
    frames -= take;
    if (spu->stage_frames >= SPU_STAGE_FRAMES) {
      spu_flush(spu);
    }
  }
}

static void spu_process_pending(Spu* spu) {
  u32 pending = spu->pending_mask;
  spu->pending_mask = 0;
  while (pending != 0) {
    u32 i = (u32)std::countr_zero(pending);
    pending &= pending - 1u;
    SpuVoice* voice = &spu->voice[i];
    if (voice->kon_pending) {
      voice->kon_pending = false;
      voice_key_on(spu, voice, i);
      spu->active_mask |= 1u << i;
    }
    if (voice->kof_pending) {
      voice->kof_pending = false;
      if (voice->playing && voice->env_phase != SpuEnvPhase::Off &&
          voice->env_phase != SpuEnvPhase::Release) {
        voice_env_begin(spu, voice, i, SpuEnvPhase::Release);
      }
    }
  }
}

static SLOP_FORCEINLINE void spu_noise_step(u64* lfsr, s16* sample,
                                            u32* counter, u32 divisor) {
  (*counter)++;
  if (*counter >= divisor) {
    *counter = 0;
    u32 bit =
        ((*lfsr >> 15) ^ (*lfsr >> 12) ^ (*lfsr >> 11) ^ (*lfsr >> 10) ^ 1u) &
        1u;
    *lfsr = ((*lfsr << 1) | (u64)bit) & SPU_NOISE_LFSR_MASK;
    *sample = (s16)*lfsr;
  }
}

static SLOP_FORCEINLINE void spu_mix_voice(SpuVoice* voice, s64* mix_left,
                                           s64* mix_right, s16 sample) {
  voice->out = sample;
  s32 left = ((s32)sample * (s32)voice->volume_left) >> SPU_VOLUME_SHIFT;
  if (voice->volume_right == voice->volume_left) {
    *mix_left += left;
    *mix_right += left;
  } else {
    *mix_left += left;
    *mix_right += ((s32)sample * (s32)voice->volume_right) >> SPU_VOLUME_SHIFT;
  }
}

static void spu_sample_tick(Spu* spu) {
  // The 24-voice sum and the main-volume product exceed s32 on loud
  // passages, so keep the accumulator wide and saturate once at the output.
  // ps1_docs/spu/soundprocessingunitspu.md
  s64 mix_left = 0;
  s64 mix_right = 0;

  // ps1_docs/spu/soundprocessingunitspu.md, SPU Noise Generator. The LFSR is
  // clocked at the average rate for the current shift and step, which is what
  // the control register selects. Voices can only consume it while the noise
  // mask is non-empty, so an all-digital session does not clock the generator
  // at all.
  if (spu->noise_mask != 0) {
    spu_noise_step(&spu->noise_lfsr, &spu->noise_sample, &spu->noise_counter,
                   spu->noise_divisor);
  }

  if (spu->pending_mask != 0) {
    spu_process_pending(spu);
  }

  bool plain = spu_voices_plain(spu);
  u32 active = spu->active_mask;
  if (plain) {
    while (active != 0) {
      u32 i = (u32)std::countr_zero(active);
      active &= active - 1u;
      SpuVoice* voice = &spu->voice[i];
      DCHECK(voice->playing);
      s16 sample = voice_tick_plain(spu, voice, i);
      spu_mix_voice(voice, &mix_left, &mix_right, sample);
    }
  } else {
    while (active != 0) {
      u32 i = (u32)std::countr_zero(active);
      active &= active - 1u;
      SpuVoice* voice = &spu->voice[i];
      DCHECK(voice->playing);
      bool noise = ((spu->noise_mask >> i) & 1u) != 0;
      bool sweep = spu->voice_hot[i].sweep_active;
      bool pmon = i > 0 && ((spu->pmon_mask >> i) & 1u) != 0;
      s16 sample =
          voice_tick(spu, voice, i, noise, sweep, pmon, spu->noise_sample);
      spu_mix_voice(voice, &mix_left, &mix_right, sample);
    }
  }

  // ps1_docs/spu/soundprocessingunitspu.md, ATTR: bit15 enables the SPU and
  // bit14 unmutes it. Main volume is applied after the voice sum.
  if (!spu_voices_enabled(spu)) {
    mix_left = 0;
    mix_right = 0;
  } else {
    // Main volume uses the same volume/2 encoding as a direct voice
    // volume, so 3FFFh is full scale.
    s32 main_left = direct_volume(spu->regs[SPU_OFFSET_MVOLL >> 1]);
    s32 main_right = direct_volume(spu->regs[SPU_OFFSET_MVOLR >> 1]);
    mix_left = spu_scale_main_volume(mix_left, main_left);
    mix_right = spu_scale_main_volume(mix_right, main_right);
  }

  // CD audio has its own volume and bypasses the SPU enable and mute bits.
  // The source advances every output frame whether or not I2SA is enabled;
  // the enable bit gates only the mix.
  // ps1_docs/spu/soundprocessingunitspu.md, ATTR and AVOLL/AVOLR.
  s16 cd_left = 0;
  s16 cd_right = 0;
  if (spu->cd_source.frame) {
    spu->cd_source.frame(spu->cd_source.ctx, &cd_left, &cd_right);
  }
  s32 vol_left = (s16)spu->regs[SPU_OFFSET_AVOLL >> 1];
  s32 vol_right = (s16)spu->regs[SPU_OFFSET_AVOLR >> 1];
  spu_mix_cd(cd_left, cd_right, vol_left, vol_right,
             spu->control_i2sa_input != 0, &mix_left, &mix_right);

  spu_push_frame(spu, mix_left, mix_right);
}

// Block-oriented consecutive frame driver. The masks, control bits, main/CD
// volumes, and CD source pointer cannot change between register writes, so
// hoist them across the block while preserving every per-sample state update.
static void spu_process_frames(Spu* spu, u32 frames) {
  if (frames == 0) {
    return;
  }
  bool const plain = spu_voices_plain(spu);
  bool const noise_on = spu->noise_mask != 0;
  bool const voices_on = spu_voices_enabled(spu);
  s32 const main_left = direct_volume(spu->regs[SPU_OFFSET_MVOLL >> 1]);
  s32 const main_right = direct_volume(spu->regs[SPU_OFFSET_MVOLR >> 1]);
  bool const cd_block = spu->cd_source.frame_block != nullptr;
  bool const cd_frame = spu->cd_source.frame != nullptr;
  bool const cd_enabled = spu->control_i2sa_input != 0;
  s32 const cd_vol_left = (s16)spu->regs[SPU_OFFSET_AVOLL >> 1];
  s32 const cd_vol_right = (s16)spu->regs[SPU_OFFSET_AVOLR >> 1];

  u64 noise_lfsr = spu->noise_lfsr;
  s16 noise_sample = spu->noise_sample;
  u32 noise_counter = spu->noise_counter;
  u32 const noise_divisor = spu->noise_divisor;
  u32 const pmon_mask = spu->pmon_mask;
  u32 const noise_mask = spu->noise_mask;
  u32 const sweep_mask = spu->sweep_mask;

  s16* const stage = spu->stage;
  u32 stage_frames = spu->stage_frames;
  s16 cd_buf[SPU_CD_BLOCK_CHUNK_FRAMES * 2];
  u32 remaining = frames;
  bool first_sample = true;
  while (remaining > 0) {
    u32 const chunk = remaining < SPU_CD_BLOCK_CHUNK_FRAMES
                          ? remaining
                          : SPU_CD_BLOCK_CHUNK_FRAMES;
    if (cd_block) {
      spu->cd_source.frame_block(spu->cd_source.ctx, cd_buf, chunk);
    }
    for (u32 frame = 0; frame < chunk; frame++) {
      if (noise_on) {
        spu_noise_step(&noise_lfsr, &noise_sample, &noise_counter,
                       noise_divisor);
      }
      if (first_sample) {
        spu_process_pending(spu);
        first_sample = false;
      }

      s64 mix_left = 0;
      s64 mix_right = 0;
      u32 active = spu->active_mask;
      if (plain) {
        while (active != 0) {
          u32 i = (u32)std::countr_zero(active);
          active &= active - 1u;
          SpuVoice* voice = &spu->voice[i];
          DCHECK(voice->playing);
          s16 sample = voice_tick_plain(spu, voice, i);
          spu_mix_voice(voice, &mix_left, &mix_right, sample);
        }
      } else {
        while (active != 0) {
          u32 i = (u32)std::countr_zero(active);
          active &= active - 1u;
          SpuVoice* voice = &spu->voice[i];
          DCHECK(voice->playing);
          bool noise = ((noise_mask >> i) & 1u) != 0;
          bool sweep = ((sweep_mask >> i) & 1u) != 0;
          bool pmon = i > 0 && ((pmon_mask >> i) & 1u) != 0;
          s16 sample =
              voice_tick(spu, voice, i, noise, sweep, pmon, noise_sample);
          spu_mix_voice(voice, &mix_left, &mix_right, sample);
        }
      }

      if (!voices_on) {
        mix_left = 0;
        mix_right = 0;
      } else {
        mix_left = spu_scale_main_volume(mix_left, main_left);
        mix_right = spu_scale_main_volume(mix_right, main_right);
      }

      s16 cd_left = 0;
      s16 cd_right = 0;
      if (cd_block) {
        cd_left = cd_buf[frame * 2];
        cd_right = cd_buf[frame * 2 + 1];
      } else if (cd_frame) {
        spu->cd_source.frame(spu->cd_source.ctx, &cd_left, &cd_right);
      }
      spu_mix_cd(cd_left, cd_right, cd_vol_left, cd_vol_right, cd_enabled,
                 &mix_left, &mix_right);

      stage[stage_frames * 2] = clamp_s16(mix_left);
      stage[stage_frames * 2 + 1] = clamp_s16(mix_right);
      stage_frames++;
      if (stage_frames >= SPU_STAGE_FRAMES) {
        spu->stage_frames = stage_frames;
        spu_flush(spu);
        stage_frames = 0;
      }
    }
    remaining -= chunk;
  }
  spu->stage_frames = stage_frames;
  if (noise_on) {
    spu->noise_lfsr = noise_lfsr;
    spu->noise_sample = noise_sample;
    spu->noise_counter = noise_counter;
  }
}
static bool spu_has_cd_source(Spu const* spu) {
  return spu->cd_source.frame != nullptr ||
         spu->cd_source.frame_block != nullptr;
}

bool spu_sample_idle(Spu const* spu) {
  DCHECK(spu);
  if (spu->active_mask != 0 || spu->pending_mask != 0 || spu->sweep_mask != 0 ||
      spu->noise_mask != 0) {
    return false;
  }
  if (spu->transfer_busy || spu->fifo_count != 0) {
    return false;
  }
  if (spu_irq_level(spu)) {
    return false;
  }
  if (spu_has_cd_source(spu) && (spu->cd_source.active == nullptr ||
                                 spu->cd_source.active(spu->cd_source.ctx))) {
    return false;
  }
  return true;
}

void spu_step(Spu* spu, u32 cycles) {
  DCHECK(spu);
  spu->cycle_accum += cycles;
  if (spu->cycle_accum < SPU_SAMPLE_CYCLES) {
    return;
  }
  u32 const frames = spu->cycle_accum / SPU_SAMPLE_CYCLES;
  spu->cycle_accum %= SPU_SAMPLE_CYCLES;
  if (spu_sample_idle(spu)) {
    spu_push_silence_frames(spu, frames);
    return;
  }
  if (frames == 1) {
    spu_sample_tick(spu);
    return;
  }
  spu_process_frames(spu, frames);
}

void spu_advance_frames(Spu* spu, u32 frames) {
  DCHECK(spu);
  spu_step(spu, frames * SPU_SAMPLE_CYCLES);
  spu_flush(spu);
}

void spu_test_advance_frames_reference(Spu* spu, u32 frames) {
  DCHECK(spu);
  for (u32 i = 0; i < frames; i++) {
    spu_sample_tick(spu);
  }
  spu_flush(spu);
}

u32 spu_next_sample_cycles(Spu const* spu) {
  DCHECK(spu);
  u32 remainder = spu->cycle_accum % SPU_SAMPLE_CYCLES;
  return SPU_SAMPLE_CYCLES - remainder;
}

u32 spu_next_observable_cycles(Spu const* spu) {
  DCHECK(spu);
  u32 const next_sample = spu_next_sample_cycles(spu);
  if (!spu_sample_idle(spu)) {
    return next_sample;
  }
  return next_sample + (SPU_IDLE_BATCH_FRAMES - 1u) * (u32)SPU_SAMPLE_CYCLES;
}

// --- Register interface -----------------------------------------------------

static u32 spu_endx_bits(Spu const* spu, u32 first_voice, u32 count) {
  u32 value = 0;
  for (u32 i = 0; i < count; i++) {
    if (spu->voice[first_voice + i].endx) {
      value |= 1u << i;
    }
  }
  return value;
}

static u32 spu_read_halfword(Spu* spu, u32 offset) {
  offset &= SPU_SIZE - 1u;

  if (offset < SPU_OFFSET_MVOLL) {
    u32 voice = voice_index(offset);
    u32 sub = voice_sub_offset(offset);
    DCHECK(voice < SPU_VOICE_COUNT);
    SpuVoice* v = &spu->voice[voice];
    if (sub == SPU_VOICE_ENVX) {
      return v->env_level;
    }
    if (sub == SPU_VOICE_LSAX) {
      return v->repeat_address;
    }
    return spu->regs[offset >> 1];
  }

  if (offset == SPU_OFFSET_ENDX0) {
    return spu_endx_bits(spu, 0, SPU_VOICE_BANK_SIZE);
  }
  if (offset == SPU_OFFSET_ENDX1) {
    return spu_endx_bits(spu, SPU_VOICE_BANK_SIZE,
                         SPU_VOICE_COUNT - SPU_VOICE_BANK_SIZE);
  }
  if (offset == SPU_OFFSET_TSA) {
    return spu->transfer_address & 0xFFFFu;
  }
  if (offset == SPU_OFFSET_SPUSTAT) {
    u32 value = spu->status & SPU_STAT_MODE_MASK;
    SpuTransferMode mode = spu_transfer_mode(spu);
    if (spu->irq) {
      value |= SPU_STAT_IRQ;
    }
    if (spu->fifo_count != 0 || mode == SpuTransferMode::DmaWrite ||
        mode == SpuTransferMode::DmaRead) {
      value |= SPU_STAT_TRANSFER_REQUEST;
    }
    if (mode == SpuTransferMode::DmaRead) {
      value |= SPU_STAT_DMA_READ;
    }
    if (mode == SpuTransferMode::DmaWrite) {
      value |= SPU_STAT_DMA_WRITE;
    }
    if (spu->transfer_busy || spu->fifo_count != 0) {
      value |= SPU_STAT_BUSY;
    }
    return value;
  }
  if (offset >= SPU_OFFSET_VOLXL) {
    u32 voice = (offset - SPU_OFFSET_VOLXL) / 4u;
    u32 sub = ((offset - SPU_OFFSET_VOLXL) & 3u) >> 1;
    if (voice < SPU_VOICE_COUNT) {
      return (u16)(sub == 0 ? spu->voice[voice].volume_left
                            : spu->voice[voice].volume_right);
    }
  }

  return spu->regs[offset >> 1];
}

u32 spu_read(Spu* spu, u32 offset, u32 width) {
  DCHECK(spu);
  u32 value = spu_read_halfword(spu, offset & ~1u);
  if (width == 4) {
    value |= spu_read_halfword(spu, (offset & ~1u) + 2u) << 16;
    return value;
  }
  return (value >> ((offset & 1u) * 8u)) & width_mask(width);
}

static void spu_set_sweep_active(Spu* spu, u32 index, bool active) {
  spu->voice_hot[index].sweep_active = active;
  if (active) {
    spu->sweep_mask |= 1u << index;
  } else {
    spu->sweep_mask &= ~(1u << index);
  }
}

static void voice_apply_volume(Spu* spu, SpuVoice* voice, u32 index, bool left,
                               u16 value) {
  // ps1_docs/spu/soundprocessingunitspu.md, VOLL: bit15 selects sweep mode.
  if ((value & SPU_SWEEP_MODE_BIT) == 0) {
    if (left) {
      voice->volume_left = direct_volume(value);
      voice->sweep_left.active = false;
    } else {
      voice->volume_right = direct_volume(value);
      voice->sweep_right.active = false;
    }
    bool active = voice->sweep_left.active || voice->sweep_right.active;
    spu_set_sweep_active(spu, index, active);
    return;
  }

  // Sweep mode: precalculate the step and counter increment like ADSR.
  u32 shift = ((u32)value >> SPU_SWEEP_SHIFT_SHIFT) & SPU_SWEEP_SHIFT_MASK;
  u32 step_value = (u32)value & SPU_SWEEP_STEP_MASK;
  bool decreasing = (value & SPU_SWEEP_DECREASING_BIT) != 0;
  bool negative = (value & SPU_SWEEP_NEGATIVE_BIT) != 0;

  bool never = shift == SPU_ENV_NEVER_SHIFT && step_value == 3u;
  u32 shift_clamped = shift > SPU_ENV_MAX_SHIFT ? SPU_ENV_MAX_SHIFT : shift;
  SpuEnvRates rates =
      env_rates(shift_clamped, step_value, decreasing != negative);

  SpuSweep* sweep = left ? &voice->sweep_left : &voice->sweep_right;
  sweep->step = rates.step;
  sweep->inc = never ? 0u : (rates.inc > 0u ? rates.inc : 1u);
  sweep->shift = shift_clamped;
  sweep->counter = 0;
  sweep->active = true;
  sweep->exponential = (value & SPU_SWEEP_EXPONENTIAL_BIT) != 0;
  sweep->negative = negative;
  spu_set_sweep_active(spu, index, true);
}

static u32 spu_reg_pair(Spu const* spu, u32 first, u32 second) {
  return (u32)spu->regs[first >> 1] | ((u32)spu->regs[second >> 1] << 16);
}

static void spu_apply_key_mask(Spu* spu, u32 base, u16 bits, bool key_on) {
  for (u32 i = 0; i < SPU_VOICE_BANK_SIZE && base + i < SPU_VOICE_COUNT; i++) {
    if ((bits & (1u << i)) == 0) {
      continue;
    }
    SpuVoice* voice = &spu->voice[base + i];
    if (key_on) {
      voice->kon_pending = true;
      voice->kof_pending = false;
    } else {
      voice->kof_pending = true;
    }
    spu->pending_mask |= 1u << (base + i);
  }
}

static u32 spu_noise_divisor(u32 noise_shift, u32 noise_step) {
  u32 const period =
      SPU_NOISE_PERIOD_CYCLES >>
      (noise_shift > SPU_NOISE_MAX_SHIFT ? SPU_NOISE_MAX_SHIFT : noise_shift);
  u32 const divisor = period / (SPU_NOISE_STEP_BASE + noise_step);
  return divisor > 0u ? divisor : 1u;
}

static void spu_write_halfword(Spu* spu, u32 offset, u32 value) {
  offset &= SPU_SIZE - 1u;
  u16 half = (u16)value;

  if (offset < SPU_OFFSET_MVOLL) {
    u32 voice = voice_index(offset);
    u32 sub = voice_sub_offset(offset);
    DCHECK(voice < SPU_VOICE_COUNT);
    spu->regs[offset >> 1] = half;
    SpuVoice* v = &spu->voice[voice];
    switch (sub) {
    case SPU_VOICE_VOLL:
      v->vol_left_reg = half;
      voice_apply_volume(spu, v, voice, true, half);
      break;
    case SPU_VOICE_VOLR:
      v->vol_right_reg = half;
      voice_apply_volume(spu, v, voice, false, half);
      break;
    case SPU_VOICE_PITCH:
      v->pitch_reg = half;
      break;
    case SPU_VOICE_SSA:
      v->start_address = half;
      break;
    case SPU_VOICE_ADSR1:
      v->adsr1_reg = half;
      break;
    case SPU_VOICE_ADSR2:
      v->adsr2_reg = half;
      break;
    case SPU_VOICE_ENVX:
      v->env_level = half;
      break;
    case SPU_VOICE_LSAX:
      // Writing LSAX latches the loop address until the next key on.
      v->repeat_address = half;
      v->loop_override = true;
      break;
    default:
      break;
    }
    return;
  }

  spu->regs[offset >> 1] = half;

  if (offset == SPU_OFFSET_PMON0 || offset == SPU_OFFSET_PMON1) {
    spu->pmon_mask = spu_reg_pair(spu, SPU_OFFSET_PMON0, SPU_OFFSET_PMON1);
  } else if (offset == SPU_OFFSET_NON0 || offset == SPU_OFFSET_NON1) {
    spu->noise_mask = spu_reg_pair(spu, SPU_OFFSET_NON0, SPU_OFFSET_NON1);
  }

  if (offset == SPU_OFFSET_KON0 || offset == SPU_OFFSET_KON1) {
    u32 base = offset == SPU_OFFSET_KON0 ? 0u : SPU_VOICE_BANK_SIZE;
    spu_apply_key_mask(spu, base, half, true);
    return;
  }
  if (offset == SPU_OFFSET_KOF0 || offset == SPU_OFFSET_KOF1) {
    u32 base = offset == SPU_OFFSET_KOF0 ? 0u : SPU_VOICE_BANK_SIZE;
    spu_apply_key_mask(spu, base, half, false);
    return;
  }
  if (offset == SPU_OFFSET_TSA) {
    spu->transfer_address = half & 0xFFFFu;
    spu->transfer_current =
        (spu->transfer_address * SPU_ADDRESS_UNIT_BYTES) & SPU_RAM_MASK;
    return;
  }
  if (offset == SPU_OFFSET_FIFO) {
    if (spu->fifo_count < SPU_FIFO_HALFWORDS) {
      spu->fifo[spu->fifo_count++] = half;
    }
    if (spu_transfer_mode(spu) == SpuTransferMode::ManualWrite) {
      spu_drain_fifo(spu);
    }
    return;
  }
  if (offset == SPU_OFFSET_SPUCNT) {
    spu->control = half;
    if (spu->control_irq_enable == 0) {
      spu->irq = false; // ATTR bit 6 clear acknowledges the request
    }
    // The low six bits settle into SPUSTAT. Applying them on write keeps
    // status polls in the test ROMs deterministic and stays inside the
    // documented one-sample window.
    spu->status = (u16)((spu->status & ~SPU_STAT_MODE_MASK) |
                        (half & SPU_STAT_MODE_MASK));
    spu->noise_divisor = spu_noise_divisor((u32)spu->control_noise_shift,
                                           (u32)spu->control_noise_step);
    if (spu_transfer_mode(spu) == SpuTransferMode::ManualWrite) {
      spu_drain_fifo(spu);
    }
    return;
  }
  if (offset == SPU_OFFSET_SPUSTAT) {
    // STATX is read-only.
    return;
  }
}

void spu_write(Spu* spu, u32 offset, u32 value, u32 width) {
  DCHECK(spu);
  switch (width) {
  case 1:
    // Odd byte writes are ignored; even byte writes act as a halfword
    // write of the byte duplicated into both halves.
    if ((offset & 1u) != 0) {
      return;
    }
    spu_write_halfword(spu, offset, (value & 0xFFu) * 0x0101u);
    return;
  case 2:
    spu_write_halfword(spu, offset, value & 0xFFFFu);
    return;
  default:
    spu_write_halfword(spu, offset, value & 0xFFFFu);
    spu_write_halfword(spu, offset + 2u, (value >> 16) & 0xFFFFu);
    return;
  }
}
