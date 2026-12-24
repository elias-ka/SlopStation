#pragma once

#include "base.h"
#include "bit_field.h"

// Sound Processing Unit. ps1_docs/spu/soundprocessingunitspu.md
//
// Register map (halfword offsets from SPU_BASE):
//   000h + 10h*N  VOLL VOLR PITCH SSA ADSR1 ADSR2 ENVX LSAX
//   180h          MVOLL MVOLR EVOLL EVOLR
//   188h          KON0 KON1 KOF0 KOF1
//   190h          PMON0 PMON1 NON0 NON1 EON0 EON1
//   19Ch          ENDX0 ENDX1
//   1A2h          ESA (reverb work area, stored only)
//   1A4h          IRQA (voice IRQ address, in 8-byte units)
//   1A6h          TSA, transfer address in 8-byte units
//   1A8h          data FIFO
//   1AAh          SPUCNT
//   1ACh          RAM_CTRL (stored only)
//   1AEh          SPUSTAT
//   1B0h          AVOLL AVOLR BVOLL BVOLR (stored only; CD/PIO input)
//   1B8h          MVOLXL MVOLXR
//   1E00h + 4*N   VOLXL VOLXR (current voice volume)
//
// Timing: the CPU clock is 33,868,800 Hz and the sample rate is 44,100 Hz, so
// one stereo frame is produced per 768 CPU cycles. The SPU advances from the
// machine step's cycle count like every other device.
//
// Deliberate deviations from the hardware documentation:
//   - Reverb and the four capture buffers are not implemented.
//   - The DEV4_DELAY 32-bit write halfword loss is not modelled; writes are
//     reliable.
//   - An 8-bit write to an even address stores the byte in both halves. The
//     documented behaviour (the low halfword of the source register) needs
//     information the bus interface does not carry.
//   - Key-on is serviced at the next sample tick instead of the documented
//     two-sample grid, and the four silent samples after key-on are skipped.
//   - The noise generator clocks at the documented average rate for a given
//     shift and step rather than at the exact eighth-of-period positions.
// `openspec/changes/spu-core/design.md` records the reasoning for each.

// Decoded nibble base value for each block shift, ps1_docs/cdr/cdromformat.md,
// Sample Data (BRR/SPU-ADPCM): ((s16)(nibble << 12)) >> shift. Shared with the
// CD-ROM XA-ADPCM decoder for its equivalent signed-nibble scaling.
struct SpuNibbleTable {
  s16 values[16][16];
  constexpr SpuNibbleTable() : values{} {
    for (u32 shift = 0; shift < 16; shift++) {
      for (u32 nibble = 0; nibble < 16; nibble++) {
        values[shift][nibble] = (s16)(((s16)(nibble << 12)) >> shift);
      }
    }
  }
};
inline constexpr SpuNibbleTable SPU_NIBBLE{};

enum : u32 {
  SPU_BASE = 0x1F801C00,
  SPU_SIZE = 0x400,
  SPU_IO_OFFSET = SPU_BASE - 0x1F801000,
  SPU_REG_COUNT = SPU_SIZE / 2,
  SPU_RAM_SIZE = 512 * 1024,
  SPU_RAM_MASK = SPU_RAM_SIZE - 1,
  SPU_SAMPLE_CYCLES = 768,
  SPU_VOICE_COUNT = 24,
  SPU_STAGE_FRAMES = 256,
  // Idle cycle-clock batching: when no sample tick can change observable SPU
  // or CD-audio state, advance silent output one stage block at a time instead
  // of waking the scheduler every sample.
  SPU_IDLE_BATCH_FRAMES = 256,
  SPU_FIFO_HALFWORDS = 32,

  SPU_VOICE_REG_SIZE = 0x10,
  SPU_OFFSET_MVOLL = 0x180,
  SPU_OFFSET_MVOLR = 0x182,
  SPU_OFFSET_EVOLL = 0x184,
  SPU_OFFSET_EVOLR = 0x186,
  SPU_OFFSET_KON0 = 0x188,
  SPU_OFFSET_KON1 = 0x18A,
  SPU_OFFSET_KOF0 = 0x18C,
  SPU_OFFSET_KOF1 = 0x18E,
  SPU_OFFSET_PMON0 = 0x190,
  SPU_OFFSET_PMON1 = 0x192,
  SPU_OFFSET_NON0 = 0x194,
  SPU_OFFSET_NON1 = 0x196,
  SPU_OFFSET_EON0 = 0x198,
  SPU_OFFSET_EON1 = 0x19A,
  SPU_OFFSET_ENDX0 = 0x19C,
  SPU_OFFSET_ENDX1 = 0x19E,
  SPU_OFFSET_ESA = 0x1A2,
  SPU_OFFSET_IRQA = 0x1A4,
  SPU_OFFSET_TSA = 0x1A6,
  SPU_OFFSET_FIFO = 0x1A8,
  SPU_OFFSET_SPUCNT = 0x1AA,
  SPU_OFFSET_RAM_CTRL = 0x1AC,
  SPU_OFFSET_SPUSTAT = 0x1AE,
  SPU_OFFSET_AVOLL = 0x1B0,
  SPU_OFFSET_AVOLR = 0x1B2,
  SPU_OFFSET_BVOLL = 0x1B4,
  SPU_OFFSET_BVOLR = 0x1B6,
  SPU_OFFSET_MVOLXL = 0x1B8,
  SPU_OFFSET_MVOLXR = 0x1BA,
  SPU_OFFSET_VOLXL = 0x200,
  SPU_OFFSET_VOLXR = 0x202,
};

// Voice register sub-offsets, in halfwords from the voice base.
enum : u32 {
  SPU_VOICE_VOLL = 0,
  SPU_VOICE_VOLR = 1,
  SPU_VOICE_PITCH = 2,
  SPU_VOICE_SSA = 3,
  SPU_VOICE_ADSR1 = 4,
  SPU_VOICE_ADSR2 = 5,
  SPU_VOICE_ENVX = 6,
  SPU_VOICE_LSAX = 7,
};

// ps1_docs/spu/soundprocessingunitspu.md, ATTR (SPUCNT).
enum : u32 {
  // Transfer-mode bits 4-5, mirrored into SPUSTAT; the register fields
  // themselves live in the Spu.control view above.
  SPU_CNT_MODE_SHIFT = 4,
  SPU_CNT_MODE_MASK = 3u << SPU_CNT_MODE_SHIFT,
};

// SPUCNT transfer modes (bits 5-4).
enum class SpuTransferMode : u8 {
  Stop = 0,
  ManualWrite = 1,
  DmaWrite = 2,
  DmaRead = 3,
};

// ps1_docs/spu/soundprocessingunitspu.md, STATX (SPUSTAT).
enum : u32 {
  SPU_STAT_MODE_MASK = 0x3F,
  SPU_STAT_IRQ = 1u << 6,
  SPU_STAT_TRANSFER_REQUEST = 1u << 7,
  SPU_STAT_DMA_READ = 1u << 8,
  SPU_STAT_DMA_WRITE = 1u << 9,
  SPU_STAT_DMA_READ_REQUEST = 1u << 9,
  SPU_STAT_BUSY = 1u << 10,
};

// ps1_docs/spu/soundprocessingunitspu.md, voice flags.
enum : u32 {
  SPU_ADPCM_LOOP_END = 1u << 0,
  SPU_ADPCM_LOOP_REPEAT = 1u << 1,
  SPU_ADPCM_LOOP_START = 1u << 2,
};

enum class SpuEnvPhase : u8 {
  Off = 0,
  Attack,
  Decay,
  Sustain,
  Release,
};

struct SpuSweep {
  s32 step;
  u32 inc;
  u32 shift;
  u32 counter;
  bool active;
  bool exponential;
  bool negative; // phase inversion: increase saturates at -8000h
};

struct SpuVoice {
  // Register images, kept so a read returns what software wrote.
  u16 vol_left_reg;
  u16 vol_right_reg;
  u16 pitch_reg;
  u16 start_address; // SSA, in 8-byte units
  // ADSR1/ADSR2 segment fields. ps1_docs/spu/soundprocessingunitspu.md
  union {
    u16 adsr1_reg;
    BitField<0, 4, u16> adsr1_sustain_level;
    BitField<4, 4, u16> adsr1_decay_shift;
    BitField<8, 2, u16> adsr1_attack_step;
    BitField<10, 5, u16> adsr1_attack_shift;
    BitField<15, 1, u16> adsr1_attack_exp;
  };
  union {
    u16 adsr2_reg;
    BitField<0, 5, u16> adsr2_release_shift;
    BitField<5, 1, u16> adsr2_release_exp;
    BitField<6, 2, u16> adsr2_sustain_step;
    BitField<8, 5, u16> adsr2_sustain_shift;
    BitField<14, 1, u16> adsr2_sustain_dec;
    BitField<15, 1, u16> adsr2_sustain_exp;
  };

  // Sweep volumes. 1F801C00h bit 15 selects sweep mode.
  s16 volume_left;
  s16 volume_right;
  SpuSweep sweep_left;
  SpuSweep sweep_right;

  // Playback.
  u32 counter; // pitch counter; bits 12+ index the sample, 4..11 interpolate
  u32 address;
  u16 repeat_address; // LSAX, in 8-byte units
  bool loop_override;
  bool playing;
  s16 history[4]; // oldest, older, old, new
  s16 decoded[28];
  s16 adpcm_old; // adaptive filter state, in decode order
  s16 adpcm_older;
  u8 block[16];
  u8 block_sample;
  u8 block_flags;
  bool block_loaded;

  // Envelope. ps1_docs/spu/soundprocessingunitspu.md, Volume and ADSR.
  u16 env_level;
  u32 env_counter;
  s32 env_step;
  u32 env_inc;
  u32 env_shift;
  bool env_exponential;
  bool env_decreasing;
  bool env_never_steps;
  SpuEnvPhase env_phase;

  bool kon_pending;
  bool kof_pending;
  bool endx;
  s16 out;
};

// Per-voice tick state kept outside the debug-visible SpuVoice layout.
struct SpuVoiceHot {
  s32 env_base_step;
  u32 env_base_inc;
  bool sweep_active;
};

using SpuAudioFn = void (*)(void* ctx, s16 const* frames, u32 frame_count);

// Frames still queued ahead of the host device, in 44.1 kHz input units. Null
// when no playback device is open, which keeps the machine on the cycle clock.
using SpuQueuedFn = u32 (*)(void* ctx);

// Host audio destination. A null push discards frames, so headless runs and
// tests observe the same emulated state as a windowed run.
struct SpuAudioSink {
  SpuAudioFn push = nullptr;
  SpuQueuedFn queued = nullptr;
  void* ctx = nullptr;
};

struct Spu {
  u8* ram;
  u16 regs[SPU_REG_COUNT];
  SpuVoice voice[SPU_VOICE_COUNT];

  // CD-DA input. A frame callback covers per-sample callers; the optional
  // block callback renders multiple frames in one call. Null when no disc is
  // mounted.
  struct SpuCdSource {
    void (*frame)(void* ctx, s16* left, s16* right) = nullptr;
    void (*frame_block)(void* ctx, s16* interleaved, u32 frames) = nullptr;
    // Optional activity predicate. When absent a mounted frame source is
    // treated as active so tests and stand-alone callers keep exact timing.
    bool (*active)(void* ctx) = nullptr;
    void* ctx = nullptr;
  } cd_source;

  u32 cycle_accum;
  // SPUCNT attribute register. ps1_docs/spu/soundprocessingunitspu.md
  union {
    u16 control;
    BitField<0, 1, u16> control_i2sa_input;
    BitField<1, 1, u16> control_i2sb_input;
    BitField<2, 1, u16> control_i2sa_reverb;
    BitField<3, 1, u16> control_i2sb_reverb;
    BitField<4, 2, u16> control_mode;
    BitField<6, 1, u16> control_irq_enable;
    BitField<7, 1, u16> control_reverb_enable;
    BitField<8, 2, u16> control_noise_step;
    BitField<10, 4, u16> control_noise_shift;
    BitField<14, 1, u16> control_unmute;
    BitField<15, 1, u16> control_enable;
  };
  u16 status;
  bool transfer_busy;
  bool irq;      // STATX bit 6 latch
  bool irq_line; // machine edge detector for interrupt source 9

  u32 transfer_address; // TSA register, in 8-byte units
  u32 transfer_current; // internal byte address, advances during transfers
  u16 fifo[SPU_FIFO_HALFWORDS];
  u32 fifo_count;

  // Noise generator: one shared 16-bit LFSR with an average-rate clock.
  u64 noise_lfsr;
  s16 noise_sample;
  u32 noise_counter;
  u32 noise_divisor;

  // Voice flag masks, kept in step with PMON and NON.
  u32 pmon_mask;
  u32 noise_mask;

  SpuAudioSink* sink;
  s16 stage[SPU_STAGE_FRAMES * 2];
  u32 stage_frames;

  // Key-on/key-off pending and playing voices, so a sample tick only walks
  // voices that can produce output or change state.
  u32 active_mask;
  u32 pending_mask;
  u32 sweep_mask;
  SpuVoiceHot voice_hot[SPU_VOICE_COUNT];
};

void spu_init(Spu* spu, u8* ram, SpuAudioSink* sink);
void spu_reset(Spu* spu);

// Offsets are relative to SPU_BASE.
u32 spu_read(Spu* spu, u32 offset, u32 width);
void spu_write(Spu* spu, u32 offset, u32 value, u32 width);

// Advances the sample clock. One frame is produced per SPU_SAMPLE_CYCLES.
void spu_step(Spu* spu, u32 cycles);

// Produces exactly `frames` frames on the host clock and flushes them. This is
// the host-clock equivalent of advancing by `frames * SPU_SAMPLE_CYCLES`.
void spu_advance_frames(Spu* spu, u32 frames);

// Differential-test hook: advances by scalar per-sample ticks and flushes.
void spu_test_advance_frames_reference(Spu* spu, u32 frames);

// CPU cycles until the next sample boundary.
u32 spu_next_sample_cycles(Spu const* spu);

// True when a sample tick cannot change voice, noise, transfer, IRQ, or active
// CD-audio state. The predicate is conservative: any doubt keeps exact ticks.
bool spu_sample_idle(Spu const* spu);

// CPU cycles until the next observable SPU event. Active voices keep the next
// sample boundary; an idle SPU returns a bounded silent-output batch deadline.
u32 spu_next_observable_cycles(Spu const* spu);

// Delivers any staged frames to the sink. Called at a field boundary so a
// partial staging block is not held back.
void spu_flush(Spu* spu);

// DMA transfers move whole words through the internal current address.
u32 spu_transfer_read_word(Spu* spu);
void spu_transfer_write_word(Spu* spu, u32 value);
// Bulk forms move contiguous runs with one copy inside each 512 KiB wrap
// segment, preserving little-endian byte order and the transfer cursor.
void spu_transfer_read_words(Spu* spu, u32* out, u32 words);
void spu_transfer_write_words(Spu* spu, u32 const* in, u32 words);

// The applied transfer mode, which gates DMA data movement.
SpuTransferMode spu_transfer_mode(Spu const* spu);

// Interrupt source 9 level: STATX bit 6 latched and ATTR bit 6 enabled.
bool spu_irq_level(Spu const* spu);
