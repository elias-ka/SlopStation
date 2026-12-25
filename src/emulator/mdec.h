#pragma once

#include "base.h"
#include "bit_field.h"

// Macroblock decoder. ps1_docs/cpu/mdec/macroblockdecodermdec.md
enum : u32 {
  MDEC_BASE = 0x1F801820,
  MDEC_SIZE = 8,
  MDEC_INPUT_WORDS = 65536,
  MDEC_INPUT_FIFO_WORDS = 32,
  MDEC_OUTPUT_BYTES = 1024 * 1024,
  // Decode cost per 16x16 macroblock. The documented hardware rate is not
  // known; this drains a full 320x240 frame in about half a field, well
  // ahead of the 15 fps FMV input rate, while keeping each scheduler slice
  // to a few macroblocks of host work.
  MDEC_MB_CYCLES = 1024,
};

// Standard IDCT scale table. ps1_docs/cpu/mdec/macroblockdecodermdec.md,
// set_scale_table. Games upload this table, which enables the fast IDCT.
inline constexpr u16 MDEC_STANDARD_SCALE[64] = {
    0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82,
    0x7D8A, 0x6A6D, 0x471C, 0x18F8, 0xE707, 0xB8E3, 0x9592, 0x8275,
    0x7641, 0x30FB, 0xCF04, 0x89BE, 0x89BE, 0xCF04, 0x30FB, 0x7641,
    0x6A6D, 0xE707, 0x8275, 0xB8E3, 0x471C, 0x7D8A, 0x18F8, 0x9592,
    0x5A82, 0xA57D, 0xA57D, 0x5A82, 0x5A82, 0xA57D, 0xA57D, 0x5A82,
    0x471C, 0x8275, 0x18F8, 0x6A6D, 0x9592, 0xE707, 0x7D8A, 0xB8E3,
    0x30FB, 0x89BE, 0x7641, 0xCF04, 0xCF04, 0x7641, 0x89BE, 0x30FB,
    0x18F8, 0xB8E3, 0x6A6D, 0x8275, 0x7D8A, 0x9592, 0x471C, 0xE707,
};

struct Mdec {
  // Uploaded tables. They survive reset, as on hardware.
  u16 quant_y[64];
  u16 quant_uv[64];
  s16 scale[64];

  u32* input;
  u8* output;

  // MDEC1 control enables (stored bits 29-30 only).
  // ps1_docs/cpu/mdec/macroblockdecodermdec.md, MDEC1 Control/Reset.
  union {
    u32 control;
    BitField<29, 1, u32> control_data_out_enable;
    BitField<30, 1, u32> control_data_in_enable;
  };
  u32 command;
  u32 remaining;
  u32 status_low;
  iz input_words;
  iz output_bytes;
  iz output_read;
  u8 depth; // 0=4bpp, 1=8bpp, 2=24bpp, 3=15bpp
  bool signed_output;
  bool bit15;
  bool busy;
  // Incremental decode: macroblocks drain over guest cycles after the last
  // parameter word arrives, instead of all at once in the write callback.
  u32 decode_cursor; // halfword index into the input buffer
  u32 decode_cycles; // cycles accumulated toward the next macroblock
  bool decoding;
  // The uploaded scale table is the standard one, so the fast IDCT path
  // (with scalezag pre-multiplication) reproduces the direct transform.
  bool scale_standard;
};

void mdec_init(Mdec* mdec, u32* input, u8* output);
void mdec_reset(Mdec* mdec);

// Advances an in-progress decode by `cycles`, producing macroblocks as the
// per-macroblock budget allows. `mdec_next_event_cycles` reports the cycles
// until the next macroblock can start, or 0xFFFFFFFFu when idle.
void mdec_step(Mdec* mdec, u32 cycles);
u32 mdec_next_event_cycles(Mdec const* mdec);

// Offsets are relative to MDEC_BASE; offset 0 is the command/data port and
// offset 4 is the status/control port.
u32 mdec_read(Mdec* mdec, u32 offset);
void mdec_write(Mdec* mdec, u32 offset, u32 value);
