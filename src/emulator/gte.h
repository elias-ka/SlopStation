#pragma once

#include "base.h"
#include "bit_field.h"

// Geometry Transformation Engine (COP2). Register layout and command
// semantics: ps1_docs/cpu/gte/geometrytransformationenginegte.md.

// FLAG register masks shared by the interpreter and JIT register accessors.
// ps1_docs/cpu/gte/geometrytransformationenginegte.md, GTE Saturation.
inline constexpr u32 GTE_FLAG_WRITABLE_MASK = 0x7FFFF000u;
inline constexpr u32 GTE_FLAG_ERROR_SOURCES_MASK = 0x7F87E000u;
inline constexpr u32 GTE_FLAG_ERROR = 0x80000000u;

// Register and packed-field constants shared by the interpreter and JIT.
// ps1_docs/cpu/gte/geometrytransformationenginegte.md
inline constexpr u32 GTE_REG_MAC0 = 24;
inline constexpr u32 GTE_REG_MAC3 = 27;
inline constexpr u32 GTE_SXY_WORD_BYTES = 4;
inline constexpr u32 GTE_IRGB_REG_MASK = 0x7FFFu;
inline constexpr u32 GTE_IR_COMPONENT_MASK = 0x1Fu;
inline constexpr u32 GTE_IR_COMPONENT_MAX = 0x1Fu;
inline constexpr u32 GTE_IR_FRACTION_BITS = 7;
inline constexpr u32 GTE_IRGB_GREEN_SHIFT = 5;
inline constexpr u32 GTE_IRGB_BLUE_SHIFT = 10;
struct GteVertex {
  s16 x;
  s16 y;
  s16 z;
};

// RGBC color register: red, green, blue, and code bytes.
// ps1_docs/cpu/gte/geometrytransformationenginegte.md
union GteColor {
  alignas(u32) u32 value;
  BitField<0, 8, u32> r;
  BitField<8, 8, u32> g;
  BitField<16, 8, u32> b;
  BitField<24, 8, u32> code;
};

static_assert(sizeof(GteColor) == 4 && alignof(GteColor) == 4,
              "GteColor must keep the u32 register layout");

struct Gte {
  // Data registers.
  GteVertex v[3];
  GteColor rgbc;
  u16 otz;
  s16 ir[4];
  s16 sxy[4][2];
  u16 sz[4];
  GteColor rgb[3];
  u32 res1;
  s32 mac[4];
  u16 irgb;
  s32 lzcs;
  s32 lzcr;

  // Control registers. The 3x3 matrices use the GTE register packing:
  // [0][0..1] = row 0 columns 0..1, [1][0..1] = row 0 column 2 / row 1 column
  // 0, and so on; [4][0] is element 33.
  s16 rt[5][2];
  s32 tr[3];
  s16 l[5][2];
  s32 bk[3];
  s16 lr[5][2];
  s32 fc[3];
  u32 ofx;
  u32 ofy;
  u16 h;
  s16 dqa;
  s32 dqb;
  s16 zsf3;
  s16 zsf4;
  // FLAG error bits. Index-parameterized saturation sets in gte.cpp still
  // compute their bit on the raw word; these name the fixed bits.
  // ps1_docs/cpu/gte/geometrytransformationenginegte.md, GTE Saturation.
  union {
    u32 flag;
    BitField<12, 1, u32> flag_ir0_overflow;
    BitField<15, 1, u32> flag_mac0_underflow;
    BitField<16, 1, u32> flag_mac0_overflow;
    BitField<17, 1, u32> flag_divide_overflow;
    BitField<18, 1, u32> flag_sz3_overflow;
    BitField<22, 1, u32> flag_ir3_overflow;
    BitField<31, 1, u32> flag_error;
  };

  // Command fields latched from the COP2 command word.
  s32 lm;
  s32 sf;
  s32 mx;
  s32 v_sel;
  s32 cv;

  s64 s_mac0;
  s64 s_mac3;
};

void gte_reset(Gte* gte);
u32 gte_read_data(Gte* gte, u32 reg);
void gte_write_data(Gte* gte, u32 reg, u32 value);
u32 gte_read_control(Gte* gte, u32 reg);
void gte_write_control(Gte* gte, u32 reg, u32 value);

// Shared GTE register layout descriptions. Both the interpreter accessors and
// the JIT emitter consume these so register offsets, widths, sign extension,
// and special register behavior live in one table.
// ps1_docs/cpu/gte/geometrytransformationenginegte.md
enum class GteRegRead : u8 {
  None,
  Stored,
  Irgb,
  Flag,
};

enum class GteRegWrite : u8 {
  None,
  Stored,
  SxyFifo,
  Irgb,
  Lzcs,
  Flag,
};

struct GteRegAccess {
  u16 offset; // byte offset into Gte for Stored and special base fields
  u8 size;    // 2 or 4 bytes for Stored
  bool sign;  // sign-extend a 16-bit Stored read
  GteRegRead read;
  GteRegWrite write;
};

// `reg` is 0..31 for data registers and 32..63 for control registers.
GteRegAccess const* gte_data_access(u32 reg);
GteRegAccess const* gte_control_access(u32 reg);

void gte_execute(Gte* gte, u32 command);
u32 gte_command_cycles(u32 command);
