#include "mdec.h"

namespace {

// Zagzig scan order: maps a zigzag coefficient index to its raster index.
// ps1_docs/cpu/mdec/macroblockdecodermdec.md, "zagzig".
constexpr u8 ZAGZIG[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

// Fast IDCT constants and pre-multiplication factors.
// ps1_docs/cpu/mdec/macroblockdecodermdec.md, fast_idct_core, scalefactor,
// zigzag and scalezag.
constexpr u8 MDEC_ZIGZAG[64] = {
    0,  1,  5,  6,  14, 15, 27, 28, 2,  4,  7,  13, 16, 26, 29, 42,
    3,  8,  12, 17, 25, 30, 41, 43, 9,  11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54, 20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61, 35, 36, 48, 49, 57, 58, 62, 63,
};

constexpr f64 MDEC_SCALE_FACTOR[8] = {
    1.000000000, 1.387039845, 1.306562965, 1.175875602,
    1.000000000, 0.785694958, 0.541196100, 0.275899379,
};

// scalezag[zigzag[x+y*8]] = scalefactor[x] * scalefactor[y] / 8, in Q12.
struct MdecScaleZagTable {
  s32 q12[64];
  constexpr MdecScaleZagTable() : q12{} {
    for (u32 y = 0; y < 8; y++) {
      for (u32 x = 0; x < 8; x++) {
        f64 const value =
            MDEC_SCALE_FACTOR[x] * MDEC_SCALE_FACTOR[y] / 8.0 * 4096.0;
        q12[MDEC_ZIGZAG[x + y * 8]] = (s32)(value + 0.5);
      }
    }
  }
};
constexpr MdecScaleZagTable MDEC_SCALEZAG{};

// Q14 AAN constants: sqrt(2), sqrt(2)*scalefactor[2], scalefactor[2]*2,
// sqrt(2)/scalefactor[2].
constexpr s32 MDEC_C2 = 23170;
constexpr s32 MDEC_C3 = 30274;
constexpr s32 MDEC_C4 = 42813;
constexpr s32 MDEC_C5 = 17734;
constexpr s64 MDEC_FAST_ROUND = 1 << 13;

s32 sign10(u32 value) { return (s32)(value << 22) >> 22; }

s32 clamp_s32(s32 value, s32 low, s32 high) {
  return value < low ? low : (value > high ? high : value);
}

s32 round_s32(f32 value) {
  return (s32)(value >= 0.0f ? value + 0.5f : value - 0.5f);
}

u16 half_at(Mdec const* mdec, iz index) {
  return (u16)(mdec->input[index >> 1] >> ((index & 1) * 16));
}

u32 mdec_status(Mdec const* mdec) {
  u32 status = 0;
  if (mdec->output_read >= mdec->output_bytes) {
    status |= 1u << 31;
  }
  if (mdec->busy) {
    status |= 1u << 29;
  }
  // Data-in FIFO full, or the command's last word received. The FIFO holds
  // 32 words. ps1_docs/cpu/mdec/macroblockdecodermdec.md, MDEC status.
  if (mdec->busy &&
      (mdec->input_words >= MDEC_INPUT_FIFO_WORDS || mdec->remaining == 0)) {
    status |= 1u << 30;
  }
  if (mdec->control_data_in_enable != 0 && mdec->busy) {
    status |= 1u << 28;
  }
  if (mdec->control_data_out_enable != 0 &&
      mdec->output_read < mdec->output_bytes) {
    status |= 1u << 27;
  }
  status |= (u32)(mdec->depth & 3u) << 25;
  if (mdec->signed_output) {
    status |= 1u << 24;
  }
  if (mdec->bit15) {
    status |= 1u << 23;
  }
  status |= 4u << 16;
  if (mdec->busy) {
    status |= (mdec->remaining - 1u) & 0xFFFFu;
  } else if (!mdec->reset_state) {
    status |= mdec->status_low & 0xFFFFu;
  }
  return status;
}

void idct(s16 const* scale, s32 const* input, s32* output) {
  s32 temp[64];
  // Rows: transform each frequency row v into spatial x.
  for (s32 v = 0; v < 8; v++) {
    for (s32 x = 0; x < 8; x++) {
      s64 sum = 0;
      for (s32 u = 0; u < 8; u++) {
        sum += (s64)input[v * 8 + u] * (s64)scale[u * 8 + x];
      }
      temp[v * 8 + x] = (s32)((sum + 0x8000) / 0x10000);
    }
  }
  // Columns: transform each frequency column v into spatial y.
  for (s32 y = 0; y < 8; y++) {
    for (s32 x = 0; x < 8; x++) {
      s64 sum = 0;
      for (s32 v = 0; v < 8; v++) {
        sum += (s64)temp[v * 8 + x] * (s64)scale[v * 8 + y];
      }
      output[y * 8 + x] =
          clamp_s32((s32)((sum + 0x8000) / 0x10000), -0x8000, 0x7FFF);
    }
  }
}

// 80-multiply AAN transform. Input coefficients are pre-multiplied by
// scalezag in Q12, so the result is Q12 and descales once at the end.
// ps1_docs/cpu/mdec/macroblockdecodermdec.md, fast_idct_core.
void idct_fast(s32 const* input, s32* output) {
  s32 buf_a[64];
  s32 buf_b[64];
  s32 const* src = input;
  s32* dst = buf_a;

  for (u32 pass = 0; pass < 2; pass++) {
    for (u32 i = 0; i < 8; i++) {
      s32 const s0 = src[0 * 8 + i];
      s32 const s1 = src[1 * 8 + i];
      s32 const s2 = src[2 * 8 + i];
      s32 const s3 = src[3 * 8 + i];
      s32 const s4 = src[4 * 8 + i];
      s32 const s5 = src[5 * 8 + i];
      s32 const s6 = src[6 * 8 + i];
      s32 const s7 = src[7 * 8 + i];
      if ((s1 | s2 | s3 | s4 | s5 | s6 | s7) == 0) {
        for (u32 j = 0; j < 8; j++) {
          dst[i * 8 + j] = s0;
        }
        continue;
      }

      s64 z10 = (s64)s0 + s4;
      s64 z11 = (s64)s0 - s4;
      s64 z13 = (s64)s2 + s6;
      s64 z12 = (s64)s2 - s6;
      z12 = ((z12 * MDEC_C2 + MDEC_FAST_ROUND) >> 14) - z13;
      s64 const tmp0 = z10 + z13;
      s64 const tmp3 = z10 - z13;
      s64 const tmp1 = z11 + z12;
      s64 const tmp2 = z11 - z12;
      z13 = (s64)s3 + s5;
      z10 = (s64)s3 - s5;
      z11 = (s64)s1 + s7;
      z12 = (s64)s1 - s7;
      s64 const z5 = ((z12 - z10) * MDEC_C3 + MDEC_FAST_ROUND) >> 14;
      s64 const tmp7 = z11 + z13;
      s64 const tmp6 = ((z10 * MDEC_C4 + MDEC_FAST_ROUND) >> 14) + z5 - tmp7;
      s64 const tmp5 = (((z11 - z13) * MDEC_C2 + MDEC_FAST_ROUND) >> 14) - tmp6;
      s64 const tmp4 = ((z12 * MDEC_C5 + MDEC_FAST_ROUND) >> 14) - z5 + tmp5;
      dst[i * 8 + 0] = (s32)(tmp0 + tmp7);
      dst[i * 8 + 7] = (s32)(tmp0 - tmp7);
      dst[i * 8 + 1] = (s32)(tmp1 + tmp6);
      dst[i * 8 + 6] = (s32)(tmp1 - tmp6);
      dst[i * 8 + 2] = (s32)(tmp2 + tmp5);
      dst[i * 8 + 5] = (s32)(tmp2 - tmp5);
      dst[i * 8 + 4] = (s32)(tmp3 + tmp4);
      dst[i * 8 + 3] = (s32)(tmp3 - tmp4);
    }
    src = dst;
    dst = dst == buf_a ? buf_b : buf_a;
  }

  for (u32 i = 0; i < 64; i++) {
    output[i] = clamp_s32((src[i] + 2048) >> 12, -0x8000, 0x7FFF);
  }
}

bool rl_decode_block(Mdec const* mdec, iz* cursor, iz half_count, s32* block,
                     u16 const* quant) {
  mem_zero(block, (iz)sizeof(s32) * 64);

  while (*cursor < half_count && half_at(mdec, *cursor) == 0xFE00) {
    (*cursor)++;
  }
  if (*cursor >= half_count) {
    return false;
  }

  u16 n = half_at(mdec, *cursor);
  (*cursor)++;
  u32 q_scale = (n >> 10) & 0x3Fu;
  iz k = 0;
  s32 value = sign10(n & 0x3FFu) * (s32)quant[0];

  for (;;) {
    if (q_scale == 0) {
      value = sign10(n & 0x3FFu) * 2;
    }
    value = clamp_s32(value, -0x400, 0x3FF);
    // The fast IDCT expects coefficients pre-multiplied by scalezag.
    if (mdec->scale_standard) {
      value *= MDEC_SCALEZAG.q12[k];
    }
    if (q_scale > 0) {
      block[ZAGZIG[k]] = value;
    } else {
      block[k] = value;
    }

    if (*cursor >= half_count) {
      return false;
    }
    n = half_at(mdec, *cursor);
    (*cursor)++;
    k += (iz)((n >> 10) & 0x3Fu) + 1;
    if (k > 63) {
      break;
    }
    value = (sign10(n & 0x3FFu) * (s32)quant[k] * (s32)q_scale + 4) / 8;
  }
  return true;
}

void compose_macroblock(Mdec* mdec, s32 const blocks[6][64]) {
  if (mdec->depth < 2) {
    return;
  }
  bool const bpp24 = mdec->depth == 2;
  bool const signed_output = mdec->signed_output;
  bool const bit15 = mdec->bit15;
  iz bytes_per_pixel = bpp24 ? 3 : 2;
  if (mdec->output_bytes + 256 * bytes_per_pixel > MDEC_OUTPUT_BYTES) {
    return;
  }
  u8* out = mdec->output + mdec->output_bytes;

  for (u32 y = 0; y < 16; y++) {
    for (u32 x = 0; x < 16; x++) {
      iz colour_index = (iz)(x >> 1) + (iz)(y >> 1) * 8;
      s32 cr = blocks[0][colour_index];
      s32 cb = blocks[1][colour_index];
      iz luma_block = (x >> 3) + (y >> 3) * 2;
      s32 luma = blocks[2 + luma_block][(iz)(x & 7) + (iz)(y & 7) * 8];

      f32 r = (f32)luma + 1.402f * (f32)cr;
      f32 g = (f32)luma - 0.3437f * (f32)cb - 0.7143f * (f32)cr;
      f32 b = (f32)luma + 1.7754f * (f32)cb;
      s32 ri = clamp_s32(round_s32(r), -128, 127);
      s32 gi = clamp_s32(round_s32(g), -128, 127);
      s32 bi = clamp_s32(round_s32(b), -128, 127);
      if (!signed_output) {
        ri += 128;
        gi += 128;
        bi += 128;
      }

      // Output follows the VRAM pixel formats: 24bpp stores R,G,B bytes
      // and 15bpp packs R in bits 0-4. ps1_docs/gpu/video-memory-vram.md
      if (bpp24) {
        *out++ = (u8)ri;
        *out++ = (u8)gi;
        *out++ = (u8)bi;
      } else {
        u16 pixel = (u16)(((ri >> 3) & 0x1F) | (((gi >> 3) & 0x1F) << 5) |
                          (((bi >> 3) & 0x1F) << 10));
        if (bit15) {
          pixel |= 0x8000u;
        }
        *out++ = (u8)(pixel & 0xFFu);
        *out++ = (u8)(pixel >> 8);
      }
    }
  }
  mdec->output_bytes = (iz)(out - mdec->output);
}

enum class MdecDrain {
  Progress,
  Blocked,
  Finished,
};

// Decodes the macroblock at the drain cursor. On `Blocked` the cursor is left
// untouched so the macroblock is retried once more input arrives.
MdecDrain mdec_drain_macroblock(Mdec* mdec) {
  iz half_count = mdec->input_words * 2;
  iz cursor = mdec->decode_cursor;

  // Trailing FE00 padding is not part of a macroblock.
  iz probe = cursor;
  while (probe < half_count && half_at(mdec, probe) == 0xFE00) {
    probe++;
  }
  if (probe >= half_count) {
    return mdec->input_complete ? MdecDrain::Finished : MdecDrain::Blocked;
  }
  cursor = probe;

  s32 blocks[6][64];
  for (u32 block = 0; block < 6; block++) {
    u16 const* quant = block < 2 ? mdec->quant_uv : mdec->quant_y;
    if (!rl_decode_block(mdec, &cursor, half_count, blocks[block], quant)) {
      // A stream that ends mid-macroblock with input complete drops the
      // partial macroblock, as the whole-command decoder did.
      return mdec->input_complete ? MdecDrain::Finished : MdecDrain::Blocked;
    }
  }

  s32 pixels[6][64];
  for (u32 block = 0; block < 6; block++) {
    if (mdec->scale_standard) {
      idct_fast(blocks[block], pixels[block]);
    } else {
      idct(mdec->scale, blocks[block], pixels[block]);
    }
  }
  compose_macroblock(mdec, pixels);
  mdec->decode_cursor = (u32)cursor;
  if (mdec->output_bytes + 512 > MDEC_OUTPUT_BYTES) {
    return MdecDrain::Finished;
  }
  return MdecDrain::Progress;
}

void mdec_finish_decode(Mdec* mdec) {
  mdec->busy = false;
  mdec->reset_state = false;
  mdec->remaining = 0;
  mdec->status_low = 0xFFFF;
  mdec->input_words = 0;
  mdec->input_capacity = 0;
  mdec->decoding = false;
  mdec->input_complete = false;
  mdec->drain_waiting = false;
  mdec->decode_cycles = 0;
}

void load_quant_tables(Mdec* mdec) {
  for (iz i = 0; i < 64; i++) {
    u32 word = mdec->input[i >> 2];
    mdec->quant_y[i] = (u16)((word >> ((i & 3) * 8)) & 0xFFu);
  }
  if ((mdec->command & 1u) != 0) {
    for (iz i = 0; i < 64; i++) {
      u32 word = mdec->input[16 + (i >> 2)];
      mdec->quant_uv[i] = (u16)((word >> ((i & 3) * 8)) & 0xFFu);
    }
  }
}

void load_scale_table(Mdec* mdec) {
  bool standard = true;
  for (iz i = 0; i < 64; i++) {
    mdec->scale[i] = (s16)((mdec->input[i >> 1] >> ((i & 1) * 16)) & 0xFFFFu);
    if ((u16)mdec->scale[i] != MDEC_STANDARD_SCALE[i]) {
      standard = false;
    }
  }
  // Only the standard basis allows the scalezag-folded fast IDCT.
  mdec->scale_standard = standard;
}

void finish_command(Mdec* mdec) {
  u32 command = mdec->command >> 29;
  if (command == 1) {
    if (mdec->depth < 2) {
      // Monochrome output is not decoded; the command still completes.
      mdec_finish_decode(mdec);
      return;
    }
    // The parameter stream is complete; macroblocks now drain over guest
    // cycles and busy clears when the last one is decoded.
    mdec->input_complete = true;
    mdec->decoding = true;
    mdec->decode_cursor = 0;
    mdec->decode_cycles = 0;
    mdec->drain_waiting = false;
    return;
  }
  if (command == 2) {
    load_quant_tables(mdec);
  } else if (command == 3) {
    load_scale_table(mdec);
  }
  mdec->busy = false;
  mdec->reset_state = false;
  mdec->remaining = 0;
  mdec->status_low = 0xFFFF;
  mdec->input_words = 0;
  mdec->input_capacity = 0;
}

} // namespace

void mdec_init(Mdec* mdec, u32* input, u8* output) {
  mem_zero(mdec, (iz)sizeof(*mdec));
  mdec->input = input;
  mdec->output = output;
  mdec_reset(mdec);
}

void mdec_reset(Mdec* mdec) {
  mdec->control = 0;
  mdec->command = 0;
  mdec->remaining = 0;
  mdec->status_low = 0;
  mdec->input_words = 0;
  mdec->input_capacity = 0;
  mdec->output_bytes = 0;
  mdec->output_read = 0;
  mdec->depth = 0;
  mdec->signed_output = false;
  mdec->bit15 = false;
  mdec->busy = false;
  mdec->reset_state = true;
  mdec->decode_cursor = 0;
  mdec->decode_cycles = 0;
  mdec->input_complete = false;
  mdec->decoding = false;
  mdec->drain_waiting = false;
}

void mdec_step(Mdec* mdec, u32 cycles) {
  DCHECK(mdec);
  if (!mdec->decoding) {
    return;
  }
  if (mdec->drain_waiting) {
    // Nothing can advance until more input arrives; hold one macroblock's
    // worth of budget so decoding resumes immediately after it does.
    mdec->decode_cycles = MDEC_MB_CYCLES;
    return;
  }
  mdec->decode_cycles += cycles;
  while (mdec->decode_cycles >= MDEC_MB_CYCLES) {
    MdecDrain const result = mdec_drain_macroblock(mdec);
    if (result == MdecDrain::Blocked) {
      mdec->drain_waiting = true;
      mdec->decode_cycles = MDEC_MB_CYCLES;
      return;
    }
    mdec->decode_cycles -= MDEC_MB_CYCLES;
    if (result == MdecDrain::Finished) {
      mdec_finish_decode(mdec);
      return;
    }
  }
}

u32 mdec_next_event_cycles(Mdec const* mdec) {
  DCHECK(mdec);
  if (!mdec->decoding || mdec->drain_waiting) {
    return 0xFFFFFFFFu;
  }
  if (mdec->decode_cycles >= MDEC_MB_CYCLES) {
    return 0;
  }
  return MDEC_MB_CYCLES - mdec->decode_cycles;
}

u32 mdec_read(Mdec* mdec, u32 offset) {
  DCHECK(mdec);
  if ((offset & 4u) != 0) {
    return mdec_status(mdec);
  }
  if (mdec->output_read + 4 > mdec->output_bytes) {
    mdec->output_read = mdec->output_bytes;
    return 0;
  }
  u32 value = (u32)mdec->output[mdec->output_read] |
              ((u32)mdec->output[mdec->output_read + 1] << 8) |
              ((u32)mdec->output[mdec->output_read + 2] << 16) |
              ((u32)mdec->output[mdec->output_read + 3] << 24);
  mdec->output_read += 4;
  return value;
}

// MDEC0 command word. ps1_docs/cpu/mdec/macroblockdecodermdec.md, MDEC0.
union MdecCommandBits {
  u32 value;
  BitField<0, 16, u32> word_count;
  BitField<25, 1, u32> bit15;
  BitField<26, 1, u32> signed_output;
  BitField<27, 2, u32> depth;
  BitField<29, 3, u32> command;
};

void mdec_write(Mdec* mdec, u32 offset, u32 value) {
  DCHECK(mdec);
  if ((offset & 4u) != 0) {
    if ((value & 0x80000000u) != 0) {
      mdec_reset(mdec);
    } else {
      mdec->control = value & 0x60000000u;
    }
    return;
  }

  if (mdec->busy) {
    iz index = mdec->input_words;
    if (index < mdec->input_capacity && index < (iz)MDEC_INPUT_WORDS) {
      mdec->input[index] = value;
      mdec->input_words = index + 1;
      // A blocked drain can retry the macroblock that was waiting.
      mdec->drain_waiting = false;
    }
    if (mdec->remaining > 0) {
      mdec->remaining--;
    }
    if (mdec->remaining == 0) {
      finish_command(mdec);
    }
    return;
  }

  mdec->reset_state = false;
  mdec->command = value;
  MdecCommandBits cmd;
  cmd.value = value;
  mdec->depth = (u8)cmd.depth;
  mdec->signed_output = cmd.signed_output != 0;
  mdec->bit15 = cmd.bit15 != 0;
  mdec->output_bytes = 0;
  mdec->output_read = 0;

  u32 command = (u32)cmd.command;
  if (command == 1) {
    mdec->remaining = cmd.word_count;
    mdec->input_capacity = (iz)mdec->remaining;
    mdec->input_words = 0;
    mdec->busy = mdec->remaining > 0;
    if (!mdec->busy) {
      finish_command(mdec);
    }
  } else if (command == 2) {
    mdec->remaining = (cmd.word_count & 1u) != 0 ? 32u : 16u;
    mdec->input_capacity = (iz)mdec->remaining;
    mdec->input_words = 0;
    mdec->busy = true;
  } else if (command == 3) {
    mdec->remaining = 32;
    mdec->input_capacity = 32;
    mdec->input_words = 0;
    mdec->busy = true;
  } else {
    mdec->remaining = 0;
    mdec->input_capacity = 0;
    mdec->input_words = 0;
    mdec->busy = false;
    mdec->status_low = cmd.word_count;
  }
}
