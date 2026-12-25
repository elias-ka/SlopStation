#include "mdec.h"

namespace {

constexpr iz MDEC_BLOCK_SIDE = 8;
constexpr iz MDEC_BLOCK_COEFFS = MDEC_BLOCK_SIDE * MDEC_BLOCK_SIDE;
constexpr iz MDEC_MACROBLOCK_SIDE = 16;
constexpr iz MDEC_MACROBLOCK_BLOCKS = 6;
constexpr iz MDEC_MACROBLOCK_PIXELS =
    MDEC_MACROBLOCK_SIDE * MDEC_MACROBLOCK_SIDE;
constexpr iz MDEC_MACROBLOCK_MIN_BYTES = MDEC_MACROBLOCK_PIXELS * 2;
constexpr iz MDEC_QUANT_TABLE_WORDS = 16;
constexpr iz MDEC_SCALE_TABLE_WORDS = 32;

constexpr u16 MDEC_PADDING_HALFWORD = 0xFE00;
constexpr u32 MDEC_PARAM_SHIFT = 10;
constexpr u32 MDEC_PARAM_VALUE_MASK = 0x3FFu;
constexpr u32 MDEC_PARAM_RUN_MASK = 0x3Fu;
constexpr u32 MDEC_COMMAND_SHIFT = 29;
constexpr u32 MDEC_CONTROL_ENABLE_MASK = 0x60000000u;
constexpr u32 MDEC_CONTROL_RESET = 0x80000000u;

constexpr s32 MDEC_SAMPLE_MIN = -0x8000;
constexpr s32 MDEC_SAMPLE_MAX = 0x7FFF;
constexpr s32 MDEC_COEFF_MIN = -0x400;
constexpr s32 MDEC_COEFF_MAX = 0x3FF;
constexpr s32 MDEC_COLOR_CHANNEL_MIN = -128;
constexpr s32 MDEC_COLOR_CHANNEL_MAX = 127;
constexpr s32 MDEC_COLOR_OFFSET = 128;
constexpr s32 MDEC_DEQUANT_ROUND = 4;
constexpr s32 MDEC_DEQUANT_DIVISOR = 8;
constexpr u32 MDEC_BLOCK_SHIFT = 3;
constexpr u32 MDEC_BLOCK_MASK = (1u << MDEC_BLOCK_SHIFT) - 1u;
constexpr u32 MDEC_CHROMA_SHIFT = 1;
constexpr s32 MDEC_IDCT_ROUND = 0x8000;
constexpr s32 MDEC_IDCT_SHIFT = 16;
constexpr s32 MDEC_FAST_OUTPUT_ROUND = 2048;
constexpr s32 MDEC_FAST_OUTPUT_SHIFT = 12;
constexpr f32 MDEC_CR_TO_R = 1.402f;
constexpr f32 MDEC_CB_TO_G = 0.3437f;
constexpr f32 MDEC_CR_TO_G = 0.7143f;
constexpr f32 MDEC_CB_TO_B = 1.7754f;
constexpr u16 MDEC_PIXEL15_CHANNEL_MASK = 0x1Fu;
constexpr u16 MDEC_PIXEL15_BIT15 = 0x8000u;
constexpr s32 MDEC_PIXEL15_R_SHIFT = 0;
constexpr s32 MDEC_PIXEL15_G_SHIFT = 5;
constexpr s32 MDEC_PIXEL15_B_SHIFT = 10;

constexpr u32 MDEC_NO_EVENT = 0xFFFFFFFFu;

enum : u32 {
  MDEC_STAT_OUTPUT_EMPTY = 1u << 31,
  MDEC_STAT_INPUT_FULL = 1u << 30,
  MDEC_STAT_BUSY = 1u << 29,
  MDEC_STAT_DATA_IN_REQUEST = 1u << 28,
  MDEC_STAT_DATA_OUT_REQUEST = 1u << 27,
  MDEC_STAT_SIGNED_SHIFT = 24,
  MDEC_STAT_BIT15_SHIFT = 23,
  MDEC_STAT_CURRENT_BLOCK_SHIFT = 16,
  MDEC_STAT_CURRENT_BLOCK = 4u,
  MDEC_STAT_DEPTH_SHIFT = 25,
  MDEC_STAT_DEPTH_MASK = 3u,
  MDEC_STAT_REMAINING_MASK = 0xFFFFu,
};

enum class MdecCommand : u32 {
  Decode = 1,
  SetQuant = 2,
  SetScale = 3,
};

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

s32 round_color_channel(f32 value) {
  return clamp_s32(round_s32(value), MDEC_COLOR_CHANNEL_MIN,
                   MDEC_COLOR_CHANNEL_MAX);
}

u16 half_at(Mdec const* mdec, iz index) {
  return (u16)(mdec->input[index >> 1] >> ((index & 1) * 16));
}

u8 input_byte(Mdec const* mdec, iz index) {
  return (u8)(mdec->input[index >> 2] >> ((index & 3) * 8));
}

u32 mdec_status(Mdec const* mdec) {
  u32 status = 0;
  if (mdec->output_read >= mdec->output_bytes) {
    status |= MDEC_STAT_OUTPUT_EMPTY;
  }
  if (mdec->busy) {
    status |= MDEC_STAT_BUSY;
  }
  // Data-in FIFO full, or the command's last word received. The FIFO holds
  // 32 words. ps1_docs/cpu/mdec/macroblockdecodermdec.md, MDEC status.
  if (mdec->busy &&
      (mdec->input_words >= MDEC_INPUT_FIFO_WORDS || mdec->remaining == 0)) {
    status |= MDEC_STAT_INPUT_FULL;
  }
  if (mdec->control_data_in_enable != 0 && mdec->busy) {
    status |= MDEC_STAT_DATA_IN_REQUEST;
  }
  if (mdec->control_data_out_enable != 0 &&
      mdec->output_read < mdec->output_bytes) {
    status |= MDEC_STAT_DATA_OUT_REQUEST;
  }
  status |= (u32)(mdec->depth & MDEC_STAT_DEPTH_MASK) << MDEC_STAT_DEPTH_SHIFT;
  if (mdec->signed_output) {
    status |= 1u << MDEC_STAT_SIGNED_SHIFT;
  }
  if (mdec->bit15) {
    status |= 1u << MDEC_STAT_BIT15_SHIFT;
  }
  status |= MDEC_STAT_CURRENT_BLOCK << MDEC_STAT_CURRENT_BLOCK_SHIFT;
  if (mdec->busy) {
    status |= (mdec->remaining - 1u) & MDEC_STAT_REMAINING_MASK;
  } else if (!mdec->reset_state) {
    status |= mdec->status_low & MDEC_STAT_REMAINING_MASK;
  }
  return status;
}

void idct(s16 const* scale, s32 const* input, s32* output) {
  s32 temp[MDEC_BLOCK_COEFFS];
  // Rows: transform each frequency row v into spatial x.
  for (s32 v = 0; v < MDEC_BLOCK_SIDE; v++) {
    for (s32 x = 0; x < MDEC_BLOCK_SIDE; x++) {
      s64 sum = 0;
      for (s32 u = 0; u < MDEC_BLOCK_SIDE; u++) {
        sum += (s64)input[v * MDEC_BLOCK_SIDE + u] *
               (s64)scale[u * MDEC_BLOCK_SIDE + x];
      }
      temp[v * MDEC_BLOCK_SIDE + x] =
          (s32)((sum + MDEC_IDCT_ROUND) / (1 << MDEC_IDCT_SHIFT));
    }
  }
  // Columns: transform each frequency column v into spatial y.
  for (s32 y = 0; y < MDEC_BLOCK_SIDE; y++) {
    for (s32 x = 0; x < MDEC_BLOCK_SIDE; x++) {
      s64 sum = 0;
      for (s32 v = 0; v < MDEC_BLOCK_SIDE; v++) {
        sum += (s64)temp[v * MDEC_BLOCK_SIDE + x] *
               (s64)scale[v * MDEC_BLOCK_SIDE + y];
      }
      output[y * MDEC_BLOCK_SIDE + x] =
          clamp_s32((s32)((sum + MDEC_IDCT_ROUND) / (1 << MDEC_IDCT_SHIFT)),
                    MDEC_SAMPLE_MIN, MDEC_SAMPLE_MAX);
    }
  }
}

// 80-multiply AAN transform. Input coefficients are pre-multiplied by
// scalezag in Q12, so the result is Q12 and descales once at the end.
// ps1_docs/cpu/mdec/macroblockdecodermdec.md, fast_idct_core.
void idct_fast(s32 const* input, s32* output) {
  s32 buf_a[MDEC_BLOCK_COEFFS];
  s32 buf_b[MDEC_BLOCK_COEFFS];
  s32 const* src = input;
  s32* dst = buf_a;

  for (u32 pass = 0; pass < 2; pass++) {
    for (u32 i = 0; i < MDEC_BLOCK_SIDE; i++) {
      s32 const s0 = src[0 * MDEC_BLOCK_SIDE + i];
      s32 const s1 = src[1 * MDEC_BLOCK_SIDE + i];
      s32 const s2 = src[2 * MDEC_BLOCK_SIDE + i];
      s32 const s3 = src[3 * MDEC_BLOCK_SIDE + i];
      s32 const s4 = src[4 * MDEC_BLOCK_SIDE + i];
      s32 const s5 = src[5 * MDEC_BLOCK_SIDE + i];
      s32 const s6 = src[6 * MDEC_BLOCK_SIDE + i];
      s32 const s7 = src[7 * MDEC_BLOCK_SIDE + i];
      if ((s1 | s2 | s3 | s4 | s5 | s6 | s7) == 0) {
        for (u32 j = 0; j < MDEC_BLOCK_SIDE; j++) {
          dst[i * MDEC_BLOCK_SIDE + j] = s0;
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
      dst[i * MDEC_BLOCK_SIDE + 0] = (s32)(tmp0 + tmp7);
      dst[i * MDEC_BLOCK_SIDE + 7] = (s32)(tmp0 - tmp7);
      dst[i * MDEC_BLOCK_SIDE + 1] = (s32)(tmp1 + tmp6);
      dst[i * MDEC_BLOCK_SIDE + 6] = (s32)(tmp1 - tmp6);
      dst[i * MDEC_BLOCK_SIDE + 2] = (s32)(tmp2 + tmp5);
      dst[i * MDEC_BLOCK_SIDE + 5] = (s32)(tmp2 - tmp5);
      dst[i * MDEC_BLOCK_SIDE + 4] = (s32)(tmp3 + tmp4);
      dst[i * MDEC_BLOCK_SIDE + 3] = (s32)(tmp3 - tmp4);
    }
    src = dst;
    dst = dst == buf_a ? buf_b : buf_a;
  }

  for (u32 i = 0; i < MDEC_BLOCK_COEFFS; i++) {
    output[i] =
        clamp_s32((src[i] + MDEC_FAST_OUTPUT_ROUND) >> MDEC_FAST_OUTPUT_SHIFT,
                  MDEC_SAMPLE_MIN, MDEC_SAMPLE_MAX);
  }
}

bool rl_decode_block(Mdec const* mdec, iz* cursor, iz half_count, s32* block,
                     u16 const* quant) {
  mem_zero(block, (iz)sizeof(s32) * MDEC_BLOCK_COEFFS);

  while (*cursor < half_count &&
         half_at(mdec, *cursor) == MDEC_PADDING_HALFWORD) {
    (*cursor)++;
  }
  if (*cursor >= half_count) {
    return false;
  }

  u16 n = half_at(mdec, *cursor);
  (*cursor)++;
  u32 q_scale = (n >> MDEC_PARAM_SHIFT) & MDEC_PARAM_RUN_MASK;
  iz k = 0;
  s32 value = sign10(n & MDEC_PARAM_VALUE_MASK) * (s32)quant[0];

  for (;;) {
    if (q_scale == 0) {
      value = sign10(n & MDEC_PARAM_VALUE_MASK) * 2;
    }
    value = clamp_s32(value, MDEC_COEFF_MIN, MDEC_COEFF_MAX);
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
    k += (iz)(((n >> MDEC_PARAM_SHIFT) & MDEC_PARAM_RUN_MASK) + 1u);
    if (k > MDEC_BLOCK_COEFFS - 1) {
      break;
    }
    value = (sign10(n & MDEC_PARAM_VALUE_MASK) * (s32)quant[k] * (s32)q_scale +
             MDEC_DEQUANT_ROUND) /
            MDEC_DEQUANT_DIVISOR;
  }
  return true;
}

void compose_macroblock(
    Mdec* mdec, s32 const blocks[MDEC_MACROBLOCK_BLOCKS][MDEC_BLOCK_COEFFS]) {
  if (mdec->depth < 2) {
    return;
  }
  bool const bpp24 = mdec->depth == 2;
  bool const signed_output = mdec->signed_output;
  bool const bit15 = mdec->bit15;
  iz bytes_per_pixel = bpp24 ? 3 : 2;
  if (mdec->output_bytes + MDEC_MACROBLOCK_PIXELS * bytes_per_pixel >
      MDEC_OUTPUT_BYTES) {
    return;
  }
  u8* out = mdec->output + mdec->output_bytes;

  for (iz y = 0; y < MDEC_MACROBLOCK_SIDE; y++) {
    for (iz x = 0; x < MDEC_MACROBLOCK_SIDE; x++) {
      iz colour_index =
          (x >> MDEC_CHROMA_SHIFT) + (y >> MDEC_CHROMA_SHIFT) * MDEC_BLOCK_SIDE;
      s32 cr = blocks[0][colour_index];
      s32 cb = blocks[1][colour_index];
      iz luma_block = (x >> MDEC_BLOCK_SHIFT) + (y >> MDEC_BLOCK_SHIFT) * 2;
      s32 luma =
          blocks[2 + luma_block][(x & MDEC_BLOCK_MASK) +
                                 (y & MDEC_BLOCK_MASK) * MDEC_BLOCK_SIDE];

      f32 r = (f32)luma + MDEC_CR_TO_R * (f32)cr;
      f32 g = (f32)luma - MDEC_CB_TO_G * (f32)cb - MDEC_CR_TO_G * (f32)cr;
      f32 b = (f32)luma + MDEC_CB_TO_B * (f32)cb;
      s32 ri = round_color_channel(r);
      s32 gi = round_color_channel(g);
      s32 bi = round_color_channel(b);
      if (!signed_output) {
        ri += MDEC_COLOR_OFFSET;
        gi += MDEC_COLOR_OFFSET;
        bi += MDEC_COLOR_OFFSET;
      }

      // Output follows the VRAM pixel formats: 24bpp stores R,G,B bytes
      // and 15bpp packs R in bits 0-4. ps1_docs/gpu/video-memory-vram.md
      if (bpp24) {
        *out++ = (u8)ri;
        *out++ = (u8)gi;
        *out++ = (u8)bi;
      } else {
        u16 pixel = (u16)((((ri >> 3) & MDEC_PIXEL15_CHANNEL_MASK)
                           << MDEC_PIXEL15_R_SHIFT) |
                          (((gi >> 3) & MDEC_PIXEL15_CHANNEL_MASK)
                           << MDEC_PIXEL15_G_SHIFT) |
                          (((bi >> 3) & MDEC_PIXEL15_CHANNEL_MASK)
                           << MDEC_PIXEL15_B_SHIFT));
        if (bit15) {
          pixel |= MDEC_PIXEL15_BIT15;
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
  while (probe < half_count && half_at(mdec, probe) == MDEC_PADDING_HALFWORD) {
    probe++;
  }
  if (probe >= half_count) {
    return mdec->input_complete ? MdecDrain::Finished : MdecDrain::Blocked;
  }
  cursor = probe;

  s32 blocks[MDEC_MACROBLOCK_BLOCKS][MDEC_BLOCK_COEFFS];
  for (iz block = 0; block < MDEC_MACROBLOCK_BLOCKS; block++) {
    u16 const* quant = block < 2 ? mdec->quant_uv : mdec->quant_y;
    if (!rl_decode_block(mdec, &cursor, half_count, blocks[block], quant)) {
      // A stream that ends mid-macroblock with input complete drops the
      // partial macroblock, as the whole-command decoder did.
      return mdec->input_complete ? MdecDrain::Finished : MdecDrain::Blocked;
    }
  }

  s32 pixels[MDEC_MACROBLOCK_BLOCKS][MDEC_BLOCK_COEFFS];
  for (iz block = 0; block < MDEC_MACROBLOCK_BLOCKS; block++) {
    if (mdec->scale_standard) {
      idct_fast(blocks[block], pixels[block]);
    } else {
      idct(mdec->scale, blocks[block], pixels[block]);
    }
  }
  compose_macroblock(mdec, pixels);
  mdec->decode_cursor = (u32)cursor;
  if (mdec->output_bytes + MDEC_MACROBLOCK_MIN_BYTES > MDEC_OUTPUT_BYTES) {
    return MdecDrain::Finished;
  }
  return MdecDrain::Progress;
}

void mdec_finish_busy(Mdec* mdec) {
  mdec->busy = false;
  mdec->reset_state = false;
  mdec->remaining = 0;
  mdec->status_low = 0xFFFF;
  mdec->input_words = 0;
  mdec->input_capacity = 0;
}

void mdec_finish_decode(Mdec* mdec) {
  mdec_finish_busy(mdec);
  mdec->decoding = false;
  mdec->input_complete = false;
  mdec->drain_waiting = false;
  mdec->decode_cycles = 0;
}

void load_quant_tables(Mdec* mdec) {
  for (iz i = 0; i < MDEC_BLOCK_COEFFS; i++) {
    mdec->quant_y[i] = input_byte(mdec, i);
  }
  if ((mdec->command & 1u) != 0) {
    for (iz i = 0; i < MDEC_BLOCK_COEFFS; i++) {
      mdec->quant_uv[i] = input_byte(mdec, i + MDEC_BLOCK_COEFFS);
    }
  }
}

void load_scale_table(Mdec* mdec) {
  bool standard = true;
  for (iz i = 0; i < MDEC_BLOCK_COEFFS; i++) {
    mdec->scale[i] = (s16)half_at(mdec, i);
    if ((u16)mdec->scale[i] != MDEC_STANDARD_SCALE[i]) {
      standard = false;
    }
  }
  // Only the standard basis allows the scalezag-folded fast IDCT.
  mdec->scale_standard = standard;
}

MdecCommand mdec_command(Mdec const* mdec) {
  return (MdecCommand)(mdec->command >> MDEC_COMMAND_SHIFT);
}

void mdec_start_input(Mdec* mdec, u32 words) {
  mdec->remaining = words;
  mdec->input_capacity = (iz)words;
  mdec->input_words = 0;
  mdec->busy = words > 0;
}

void finish_command(Mdec* mdec) {
  MdecCommand command = mdec_command(mdec);
  if (command == MdecCommand::Decode) {
    if (mdec->depth < 2 || mdec->input_words == 0) {
      // Monochrome output is not decoded; an empty parameter stream has
      // nothing to decode; either way the command still completes.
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
  if (command == MdecCommand::SetQuant) {
    load_quant_tables(mdec);
  } else if (command == MdecCommand::SetScale) {
    load_scale_table(mdec);
  }
  mdec_finish_busy(mdec);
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
    return MDEC_NO_EVENT;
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
  constexpr iz OUTPUT_WORD_BYTES = (iz)sizeof(u32);
  if (mdec->output_read + OUTPUT_WORD_BYTES > mdec->output_bytes) {
    mdec->output_read = mdec->output_bytes;
    return 0;
  }
  u32 value = (u32)mdec->output[mdec->output_read] |
              ((u32)mdec->output[mdec->output_read + 1] << 8) |
              ((u32)mdec->output[mdec->output_read + 2] << 16) |
              ((u32)mdec->output[mdec->output_read + 3] << 24);
  mdec->output_read += OUTPUT_WORD_BYTES;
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
    if ((value & MDEC_CONTROL_RESET) != 0) {
      mdec_reset(mdec);
    } else {
      mdec->control = value & MDEC_CONTROL_ENABLE_MASK;
    }
    return;
  }

  if (mdec->busy) {
    if (mdec->remaining == 0) {
      // The parameter stream is already complete and the command is
      // processing; later writes must not re-run its completion.
      return;
    }
    iz index = mdec->input_words;
    if (index < mdec->input_capacity && index < (iz)MDEC_INPUT_WORDS) {
      mdec->input[index] = value;
      mdec->input_words = index + 1;
      // A blocked drain can retry the macroblock that was waiting.
      mdec->drain_waiting = false;
    }
    mdec->remaining--;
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

  MdecCommand command = (MdecCommand)(u32)cmd.command;
  if (command == MdecCommand::Decode) {
    mdec_start_input(mdec, cmd.word_count);
    if (!mdec->busy) {
      finish_command(mdec);
    }
  } else if (command == MdecCommand::SetQuant) {
    // Bit 0 selects one or two 64-byte quantization tables: 16 or 32 words.
    constexpr u32 FULL_QUANT_WORDS = MDEC_QUANT_TABLE_WORDS * 2;
    mdec_start_input(mdec, (cmd.word_count & 1u) != 0 ? FULL_QUANT_WORDS
                                                      : MDEC_QUANT_TABLE_WORDS);
  } else if (command == MdecCommand::SetScale) {
    mdec_start_input(mdec, MDEC_SCALE_TABLE_WORDS);
  } else {
    mdec_start_input(mdec, 0);
    mdec->status_low = cmd.word_count;
  }
}
