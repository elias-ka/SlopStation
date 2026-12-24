#include "gte.h"

#include <bit>
#include <emmintrin.h>

// Geometry Transformation Engine (COP2). Register packing, command encodings,
// saturation flags, and the UNR division table follow
// ps1_docs/cpu/gte/geometrytransformationenginegte.md.

// Unsigned Newton-Raphson reciprocal table. The 257th entry covers
// (d - 7FC0h) / 80h = 100h. ps1_docs/cpu/gte/geometrytransformationenginegte.md
static constexpr u8 UNR_TABLE[0x101] = {
    0xFF, 0xFD, 0xFB, 0xF9, 0xF7, 0xF5, 0xF3, 0xF1, 0xEF, 0xEE, 0xEC, 0xEA,
    0xE8, 0xE6, 0xE4, 0xE3, 0xE1, 0xDF, 0xDD, 0xDC, 0xDA, 0xD8, 0xD6, 0xD5,
    0xD3, 0xD1, 0xD0, 0xCE, 0xCD, 0xCB, 0xC9, 0xC8, 0xC6, 0xC5, 0xC3, 0xC1,
    0xC0, 0xBE, 0xBD, 0xBB, 0xBA, 0xB8, 0xB7, 0xB5, 0xB4, 0xB2, 0xB1, 0xB0,
    0xAE, 0xAD, 0xAB, 0xAA, 0xA9, 0xA7, 0xA6, 0xA4, 0xA3, 0xA2, 0xA0, 0x9F,
    0x9E, 0x9C, 0x9B, 0x9A, 0x99, 0x97, 0x96, 0x95, 0x94, 0x92, 0x91, 0x90,
    0x8F, 0x8D, 0x8C, 0x8B, 0x8A, 0x89, 0x87, 0x86, 0x85, 0x84, 0x83, 0x82,
    0x81, 0x7F, 0x7E, 0x7D, 0x7C, 0x7B, 0x7A, 0x79, 0x78, 0x77, 0x75, 0x74,
    0x73, 0x72, 0x71, 0x70, 0x6F, 0x6E, 0x6D, 0x6C, 0x6B, 0x6A, 0x69, 0x68,
    0x67, 0x66, 0x65, 0x64, 0x63, 0x62, 0x61, 0x60, 0x5F, 0x5E, 0x5D, 0x5D,
    0x5C, 0x5B, 0x5A, 0x59, 0x58, 0x57, 0x56, 0x55, 0x54, 0x53, 0x53, 0x52,
    0x51, 0x50, 0x4F, 0x4E, 0x4D, 0x4D, 0x4C, 0x4B, 0x4A, 0x49, 0x48, 0x48,
    0x47, 0x46, 0x45, 0x44, 0x43, 0x43, 0x42, 0x41, 0x40, 0x3F, 0x3F, 0x3E,
    0x3D, 0x3C, 0x3C, 0x3B, 0x3A, 0x39, 0x39, 0x38, 0x37, 0x36, 0x36, 0x35,
    0x34, 0x33, 0x33, 0x32, 0x31, 0x31, 0x30, 0x2F, 0x2E, 0x2E, 0x2D, 0x2C,
    0x2C, 0x2B, 0x2A, 0x2A, 0x29, 0x28, 0x28, 0x27, 0x26, 0x26, 0x25, 0x24,
    0x24, 0x23, 0x22, 0x22, 0x21, 0x20, 0x20, 0x1F, 0x1E, 0x1E, 0x1D, 0x1D,
    0x1C, 0x1B, 0x1B, 0x1A, 0x19, 0x19, 0x18, 0x18, 0x17, 0x16, 0x16, 0x15,
    0x15, 0x14, 0x14, 0x13, 0x12, 0x12, 0x11, 0x11, 0x10, 0x0F, 0x0F, 0x0E,
    0x0E, 0x0D, 0x0D, 0x0C, 0x0C, 0x0B, 0x0A, 0x0A, 0x09, 0x09, 0x08, 0x08,
    0x07, 0x07, 0x06, 0x06, 0x05, 0x05, 0x04, 0x04, 0x03, 0x03, 0x02, 0x02,
    0x01, 0x01, 0x00, 0x00, 0x00,
};

constexpr u32 GTE_FLAG_MAC1_NEG = 0x08000000u;
constexpr u32 GTE_FLAG_MAC1_POS = 0x40000000u;
constexpr u32 GTE_FLAG_IR1 = 0x01000000u;
constexpr u32 GTE_FLAG_IR3 = 0x00400000u;
constexpr u32 GTE_FLAG_COLOR_R = 0x00200000u;
constexpr u32 GTE_FLAG_SZ3 = 0x00040000u;
constexpr u32 GTE_FLAG_DIVIDE = 0x00020000u;
constexpr u32 GTE_FLAG_MAC0_POS = 0x00010000u;
constexpr u32 GTE_FLAG_MAC0_NEG = 0x00008000u;
constexpr u32 GTE_FLAG_IR0 = 0x00001000u;
constexpr u32 GTE_FLAG_ERROR = 0x80000000u;
constexpr s64 GTE_MAC_MAX = 0x7FFFFFFFFFFll;
constexpr s64 GTE_MAC_MIN = -0x80000000000ll;
constexpr s64 GTE_MAC0_MAX = 0x7FFFFFFFll;
constexpr s64 GTE_MAC0_MIN = -0x80000000ll;

struct GteVec3 {
  s64 x;
  s64 y;
  s64 z;
};

static inline s64 sign_extend_44(s64 value) {
  return (s64)((u64)value << 20) >> 20;
}

// Matrix elements are packed into 32-bit registers as documented:
// RT11RT12, RT13RT21, RT22RT23, RT31RT32, RT33.
static inline s16 matrix_element(s16 const (*matrix)[2], u32 index) {
  return matrix[index >> 1][index & 1];
}

static inline u32 gte_abs_s16(s16 value) {
  s32 v = value;
  return (u32)(v < 0 ? -v : v);
}

static inline u32 count_leading_zeroes_32(u32 value) {
  return value == 0 ? 32u : (u32)std::countl_zero(value);
}

// Left shift that normalizes a nonzero 16-bit divisor so bit 15 is set.
static inline u32 normalization_shift_16(u32 value) {
  if (value == 0) {
    return 0;
  }
  return (u32)std::countl_zero((u16)value);
}

static inline void gte_flag_mac_range(u32* flag, u32 index, s64 value) {
  if (value < GTE_MAC_MIN) {
    *flag |= GTE_FLAG_MAC1_NEG >> (index - 1);
  } else if (value > GTE_MAC_MAX) {
    *flag |= GTE_FLAG_MAC1_POS >> (index - 1);
  }
}

// Checks the 44-bit MAC range and records the overflow flag. Returns the value
// truncated to the accumulator width.
static inline s64 check_mac(Gte* gte, u32 index, s64 value) {
  if (value < GTE_MAC_MIN || value > GTE_MAC_MAX) [[unlikely]] {
    gte_flag_mac_range(&gte->flag, index, value);
    return sign_extend_44(value);
  }
  return value;
}

static inline void clamp_mac0_flag(u32* flag, s64 value) {
  if (value < GTE_MAC0_MIN) {
    *flag |= GTE_FLAG_MAC0_NEG;
  } else if (value > GTE_MAC0_MAX) {
    *flag |= GTE_FLAG_MAC0_POS;
  }
}

static inline s64 clamp_mac0(Gte* gte, s64 value) {
  gte->s_mac0 = value;
  if (value < GTE_MAC0_MIN) {
    gte->flag_mac0_underflow = 1;
  } else if (value > GTE_MAC0_MAX) {
    gte->flag_mac0_overflow = 1;
  }
  return value;
}

static inline s32 clamp_mac(Gte* gte, u32 index, s64 value) {
  if (index == 3) {
    gte->s_mac3 = value;
  }
  value = check_mac(gte, index, value);
  return (s32)(value >> gte->sf);
}

static inline s32 clamp_ir(Gte* gte, u32 index, s32 value, s32 lm) {
  s32 minimum = lm ? 0 : -0x8000;
  s32 clamped = value < minimum ? minimum : (value > 0x7FFF ? 0x7FFF : value);
  if (clamped != value) [[unlikely]] {
    gte->flag |= 0x1000000u >> (index - 1);
  }
  return clamped;
}

// IR3 uses MAC3 SAR 12 for the saturation test regardless of sf, while the
// stored value follows sf and lm.
static inline s32 clamp_ir3(Gte* gte, s64 value) {
  s32 value_sf = (s32)(value >> gte->sf);
  s32 value_12 = (s32)(value >> 12);
  s32 minimum = gte->lm ? 0 : -0x8000;

  if (value_12 < -0x8000 || value_12 > 0x7FFF) {
    gte->flag_ir3_overflow = 1;
  }
  if (value_sf < minimum) {
    return minimum;
  }
  if (value_sf > 0x7FFF) {
    return 0x7FFF;
  }
  return value_sf;
}

static inline s32 clamp_ir0_flag(u32* flag, s32 value) {
  if (value < 0) {
    *flag |= GTE_FLAG_IR0;
    return 0;
  }
  if (value > 0x1000) {
    *flag |= GTE_FLAG_IR0;
    return 0x1000;
  }
  return value;
}

static inline s32 clamp_ir0(Gte* gte, s32 value) {
  if (value < 0) {
    gte->flag_ir0_overflow = 1;
    return 0;
  }
  if (value > 0x1000) {
    gte->flag_ir0_overflow = 1;
    return 0x1000;
  }
  return value;
}

static inline s32 clamp_sxy_flag(u32* flag, u32 index, s64 value) {
  if (value < -0x400) {
    *flag |= 0x4000u >> (index - 1);
    return -0x400;
  }
  if (value > 0x3FF) {
    *flag |= 0x4000u >> (index - 1);
    return 0x3FF;
  }
  return (s32)value;
}

static inline s32 clamp_sxy(Gte* gte, u32 index, s64 value) {
  s32 clamped = value < -0x400 ? -0x400 : (value > 0x3FF ? 0x3FF : (s32)value);
  if ((s64)clamped != value) [[unlikely]] {
    gte->flag |= 0x4000u >> (index - 1);
  }
  return clamped;
}

static inline s32 clamp_sz3(Gte* gte, s32 value) {
  if (value < 0) {
    gte->flag_sz3_overflow = 1;
    return 0;
  }
  if (value > 0xFFFF) {
    gte->flag_sz3_overflow = 1;
    return 0xFFFF;
  }
  return value;
}

static inline u8 clamp_rgb_flag(u32* flag, u32 index, s32 value) {
  if (value < 0) {
    *flag |= GTE_FLAG_COLOR_R >> (index - 1);
    return 0;
  }
  if (value > 0xFF) {
    *flag |= GTE_FLAG_COLOR_R >> (index - 1);
    return 0xFF;
  }
  return (u8)value;
}

static inline u8 clamp_rgb(Gte* gte, u32 index, s32 value) {
  return clamp_rgb_flag(&gte->flag, index, value);
}

// Unsigned Newton-Raphson division used by RTPS/RTPT. The result is saturated
// to 1FFFFh on overflow or division by zero.
static inline u32 gte_divide_impl(u32 h, u32 sz3, u32* flag) {
  if (sz3 == 0 || h >= sz3 * 2) {
    *flag |= GTE_FLAG_ERROR | GTE_FLAG_DIVIDE;
    return 0x1FFFF;
  }

  u32 shift = normalization_shift_16(sz3);
  u32 n = h << shift;
  u32 d = sz3 << shift;
  u32 u = (u32)UNR_TABLE[(d - 0x7FC0u) >> 7] + 0x101;
  u32 d1 = (0x2000080u - d * u) >> 8;
  u32 d2 = (0x80u + d1 * u) >> 8;
  u64 result = ((u64)n * (u64)d2 + 0x8000u) >> 16;

  if (result > 0x1FFFFu) {
    return 0x1FFFFu;
  }
  return (u32)result;
}

static inline u32 gte_divide(Gte* gte, u32 h, u32 sz3) {
  return gte_divide_impl(h, sz3, &gte->flag);
}

static inline void gte_sxy_shift(Gte* gte) {
  gte->sxy[0][0] = gte->sxy[1][0];
  gte->sxy[0][1] = gte->sxy[1][1];
  gte->sxy[1][0] = gte->sxy[2][0];
  gte->sxy[1][1] = gte->sxy[2][1];
}

static inline u32 sxy_read(Gte const* gte, u32 index) {
  return (u32)(u16)gte->sxy[index][0] | ((u32)(u16)gte->sxy[index][1] << 16);
}

static inline void sxy_write(Gte* gte, u32 index, u32 value) {
  gte->sxy[index][0] = (s16)(value & 0xFFFFu);
  gte->sxy[index][1] = (s16)(value >> 16);
}

static inline u32 irgb_value(Gte* gte) {
  s32 r = gte->ir[1] >> 7;
  s32 g = gte->ir[2] >> 7;
  s32 b = gte->ir[3] >> 7;
  if (r < 0) {
    r = 0;
  } else if (r > 0x1F) {
    r = 0x1F;
  }
  if (g < 0) {
    g = 0;
  } else if (g > 0x1F) {
    g = 0x1F;
  }
  if (b < 0) {
    b = 0;
  } else if (b > 0x1F) {
    b = 0x1F;
  }
  gte->irgb = (u16)((u32)r | ((u32)g << 5) | ((u32)b << 10));
  return gte->irgb;
}

// Writes the top of the color FIFO from MAC1..MAC3 and shifts the older
// entries down. MAC values are already shifted by sf.
static void gte_write_color_fifo(Gte* gte) {
  gte->rgb[0].value = gte->rgb[1].value;
  gte->rgb[1].value = gte->rgb[2].value;
  u32 r = clamp_rgb_flag(&gte->flag, 1, gte->mac[1] >> 4);
  u32 g = clamp_rgb_flag(&gte->flag, 2, gte->mac[2] >> 4);
  u32 b = clamp_rgb_flag(&gte->flag, 3, gte->mac[3] >> 4);
  gte->rgb[2].value = ((u32)gte->rgbc.code << 24) | (b << 16) | (g << 8) | r;
}

// [MAC1,MAC2,MAC3] = (LLM * V) SAR (sf*12)
static GteVec3 gte_apply_light(Gte* gte, u32 vector) {
  s64 vx = gte->v[vector].x;
  s64 vy = gte->v[vector].y;
  s64 vz = gte->v[vector].z;

  GteVec3 mac;
  mac.x = (s64)matrix_element(gte->l, 0) * vx +
          (s64)matrix_element(gte->l, 1) * vy +
          (s64)matrix_element(gte->l, 2) * vz;
  mac.y = (s64)matrix_element(gte->l, 3) * vx +
          (s64)matrix_element(gte->l, 4) * vy +
          (s64)matrix_element(gte->l, 5) * vz;
  mac.z = (s64)matrix_element(gte->l, 6) * vx +
          (s64)matrix_element(gte->l, 7) * vy +
          (s64)matrix_element(gte->l, 8) * vz;

  gte->mac[1] = clamp_mac(gte, 1, mac.x);
  gte->mac[2] = clamp_mac(gte, 2, mac.y);
  gte->mac[3] = clamp_mac(gte, 3, mac.z);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
  return mac;
}

// [MAC1,MAC2,MAC3] = (BK*1000h + LCM*IR) SAR (sf*12)
static GteVec3 gte_apply_color_matrix(Gte* gte) {
  GteVec3 mac;
  mac.x = (s64)gte->bk[0] << 12;
  mac.x =
      check_mac(gte, 1, mac.x + (s64)matrix_element(gte->lr, 0) * gte->ir[1]);
  mac.x =
      check_mac(gte, 1, mac.x + (s64)matrix_element(gte->lr, 1) * gte->ir[2]);
  mac.x =
      check_mac(gte, 1, mac.x + (s64)matrix_element(gte->lr, 2) * gte->ir[3]);

  mac.y = (s64)gte->bk[1] << 12;
  mac.y =
      check_mac(gte, 2, mac.y + (s64)matrix_element(gte->lr, 3) * gte->ir[1]);
  mac.y =
      check_mac(gte, 2, mac.y + (s64)matrix_element(gte->lr, 4) * gte->ir[2]);
  mac.y =
      check_mac(gte, 2, mac.y + (s64)matrix_element(gte->lr, 5) * gte->ir[3]);

  mac.z = (s64)gte->bk[2] << 12;
  mac.z =
      check_mac(gte, 3, mac.z + (s64)matrix_element(gte->lr, 6) * gte->ir[1]);
  mac.z =
      check_mac(gte, 3, mac.z + (s64)matrix_element(gte->lr, 7) * gte->ir[2]);
  mac.z =
      check_mac(gte, 3, mac.z + (s64)matrix_element(gte->lr, 8) * gte->ir[3]);

  gte->mac[1] = clamp_mac(gte, 1, mac.x);
  gte->mac[2] = clamp_mac(gte, 2, mac.y);
  gte->mac[3] = clamp_mac(gte, 3, mac.z);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
  return mac;
}

// [MAC1,MAC2,MAC3] = [R*IR1,G*IR2,B*IR3] SHL 4
static GteVec3 gte_apply_primary(Gte* gte) {
  GteVec3 mac;
  mac.x = ((s64)gte->rgbc.r * gte->ir[1]) << 4;
  mac.y = ((s64)gte->rgbc.g * gte->ir[2]) << 4;
  mac.z = ((s64)gte->rgbc.b * gte->ir[3]) << 4;

  // RGB is 8-bit and IR is 16-bit, so these products always fit 44 bits.
  s32 sf = gte->sf;
  gte->mac[1] = (s32)(mac.x >> sf);
  gte->mac[2] = (s32)(mac.y >> sf);
  gte->mac[3] = (s32)(mac.z >> sf);
  gte->s_mac3 = mac.z;
  return mac;
}

// [MAC1,MAC2,MAC3] = MAC + (FC - MAC) * IR0, then MAC SAR (sf*12).
// The (FC - MAC) term always saturates as if lm=0.
static void gte_apply_depth_cue(Gte* gte, GteVec3 mac) {
  s32 ir1 =
      clamp_ir(gte, 1, clamp_mac(gte, 1, ((s64)gte->fc[0] << 12) - mac.x), 0);
  s32 ir2 =
      clamp_ir(gte, 2, clamp_mac(gte, 2, ((s64)gte->fc[1] << 12) - mac.y), 0);
  s32 ir3 =
      clamp_ir(gte, 3, clamp_mac(gte, 3, ((s64)gte->fc[2] << 12) - mac.z), 0);

  gte->mac[1] = clamp_mac(gte, 1, mac.x + (s64)gte->ir[0] * ir1);
  gte->mac[2] = clamp_mac(gte, 2, mac.y + (s64)gte->ir[0] * ir2);
  gte->mac[3] = clamp_mac(gte, 3, mac.z + (s64)gte->ir[0] * ir3);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
}

static void gte_rtp(Gte* gte, u32 vector, bool depth_cue) {
  s64 vx = gte->v[vector].x;
  s64 vy = gte->v[vector].y;
  s64 vz = gte->v[vector].z;

  s64 m1 = (s64)gte->tr[0] << 12;
  m1 = check_mac(gte, 1, m1 + (s64)matrix_element(gte->rt, 0) * vx);
  m1 = check_mac(gte, 1, m1 + (s64)matrix_element(gte->rt, 1) * vy);
  m1 = check_mac(gte, 1, m1 + (s64)matrix_element(gte->rt, 2) * vz);

  s64 m2 = (s64)gte->tr[1] << 12;
  m2 = check_mac(gte, 2, m2 + (s64)matrix_element(gte->rt, 3) * vx);
  m2 = check_mac(gte, 2, m2 + (s64)matrix_element(gte->rt, 4) * vy);
  m2 = check_mac(gte, 2, m2 + (s64)matrix_element(gte->rt, 5) * vz);

  s64 m3 = (s64)gte->tr[2] << 12;
  m3 = check_mac(gte, 3, m3 + (s64)matrix_element(gte->rt, 6) * vx);
  m3 = check_mac(gte, 3, m3 + (s64)matrix_element(gte->rt, 7) * vy);
  m3 = check_mac(gte, 3, m3 + (s64)matrix_element(gte->rt, 8) * vz);

  gte->mac[1] = clamp_mac(gte, 1, m1);
  gte->mac[2] = clamp_mac(gte, 2, m2);
  gte->mac[3] = clamp_mac(gte, 3, m3);

  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir3(gte, gte->s_mac3);

  gte->sz[0] = gte->sz[1];
  gte->sz[1] = gte->sz[2];
  gte->sz[2] = gte->sz[3];
  gte->sz[3] = (u16)clamp_sz3(gte, (s32)(gte->s_mac3 >> 12));

  u32 div = gte_divide(gte, gte->h & 0xFFFFu, gte->sz[3]);
  gte_sxy_shift(gte);
  gte->sxy[2][0] = (s16)clamp_sxy(
      gte, 1,
      clamp_mac0(gte, (s64)(s32)gte->ofx + (s64)gte->ir[1] * (s64)(s32)div) >>
          16);
  gte->sxy[2][1] = (s16)clamp_sxy(
      gte, 2,
      clamp_mac0(gte, (s64)(s32)gte->ofy + (s64)gte->ir[2] * (s64)(s32)div) >>
          16);

  if (depth_cue) {
    s64 mac0 = clamp_mac0(gte, (s64)gte->dqb + (s64)gte->dqa * (s64)(s32)div);
    gte->mac[0] = (s32)mac0;
    gte->ir[0] = (s16)clamp_ir0(gte, (s32)(mac0 >> 12));
  }
}

static inline __m128i gte_clamp_epi32(__m128i value, __m128i minimum,
                                      __m128i maximum, bool* saturated) {
  __m128i below = _mm_cmpgt_epi32(minimum, value);
  __m128i above = _mm_cmpgt_epi32(value, maximum);
  __m128i sat = _mm_or_si128(below, above);
  __m128i result = _mm_or_si128(_mm_andnot_si128(below, value),
                                _mm_and_si128(below, minimum));
  result = _mm_or_si128(_mm_andnot_si128(above, result),
                        _mm_and_si128(above, maximum));
  *saturated = _mm_movemask_ps(_mm_castsi128_ps(sat)) != 0;
  return result;
}

static inline s32 gte_lane2(__m128i value) {
  return _mm_cvtsi128_si32(_mm_shuffle_epi32(value, _MM_SHUFFLE(2, 2, 2, 2)));
}

// RTPT fast path: when every intermediate transform result fits in 32 bits,
// the 44-bit accumulator cannot wrap or set MAC overflow flags, and all three
// vertices fit one SSE2 vector. The scalar gte_rtp path handles everything
// outside that bound.
static bool gte_rtpt_fast(Gte* gte) {
  u32 max_matrix = 0;
  for (u32 i = 0; i < 9; i++) {
    u32 value = gte_abs_s16(matrix_element(gte->rt, i));
    max_matrix = value > max_matrix ? value : max_matrix;
  }
  u32 max_x = 0;
  u32 max_y = 0;
  u32 max_z = 0;
  for (u32 i = 0; i < 3; i++) {
    u32 x = gte_abs_s16(gte->v[i].x);
    u32 y = gte_abs_s16(gte->v[i].y);
    u32 z = gte_abs_s16(gte->v[i].z);
    max_x = x > max_x ? x : max_x;
    max_y = y > max_y ? y : max_y;
    max_z = z > max_z ? z : max_z;
  }
  u64 max_tr = 0;
  for (u32 i = 0; i < 3; i++) {
    s64 value = gte->tr[i];
    u64 mag = (u64)(value < 0 ? -value : value);
    max_tr = mag > max_tr ? mag : max_tr;
  }
  u64 bound =
      (max_tr << 12) + (u64)max_matrix * ((u64)max_x + (u64)max_y + (u64)max_z);
  if (bound > (u64)GTE_MAC0_MAX) {
    return false;
  }

  __m128i const vxy =
      _mm_setr_epi16(gte->v[0].x, gte->v[0].y, gte->v[1].x, gte->v[1].y,
                     gte->v[2].x, gte->v[2].y, 0, 0);
  __m128i const vz =
      _mm_setr_epi16(gte->v[0].z, 0, gte->v[1].z, 0, gte->v[2].z, 0, 0, 0);

  __m128i raw[3];
  for (u32 row = 0; row < 3; row++) {
    s16 m0 = matrix_element(gte->rt, row * 3 + 0);
    s16 m1 = matrix_element(gte->rt, row * 3 + 1);
    s16 m2 = matrix_element(gte->rt, row * 3 + 2);
    __m128i m01 = _mm_setr_epi16(m0, m1, m0, m1, m0, m1, 0, 0);
    __m128i m2v = _mm_setr_epi16(m2, 0, m2, 0, m2, 0, 0, 0);
    __m128i sum =
        _mm_add_epi32(_mm_madd_epi16(vxy, m01), _mm_madd_epi16(vz, m2v));
    s32 translated = (s32)((s64)gte->tr[row] * 4096);
    __m128i const lane_mask = _mm_setr_epi32(-1, -1, -1, 0);
    raw[row] = _mm_and_si128(_mm_add_epi32(sum, _mm_set1_epi32(translated)),
                             lane_mask);
  }

  __m128i const raw2_sar12 = _mm_srai_epi32(raw[2], 12);

  u32 flag = 0;
  __m128i const ir_min = _mm_set1_epi32(gte->lm ? 0 : -0x8000);
  __m128i const ir_max = _mm_set1_epi32(0x7FFF);
  __m128i macv[3];
  __m128i irv[3];
  for (u32 row = 0; row < 3; row++) {
    if (gte->sf) {
      macv[row] = row == 2 ? raw2_sar12 : _mm_srai_epi32(raw[row], 12);
    } else {
      macv[row] = raw[row];
    }
    bool saturated = false;
    irv[row] = gte_clamp_epi32(macv[row], ir_min, ir_max, &saturated);
    if (row < 2) {
      if (saturated) {
        flag |= GTE_FLAG_IR1 >> row;
      }
    } else {
      bool ir3_saturated = false;
      (void)gte_clamp_epi32(raw2_sar12, _mm_set1_epi32(-0x8000), ir_max,
                            &ir3_saturated);
      if (ir3_saturated) {
        flag |= GTE_FLAG_IR3;
      }
    }
  }

  __m128i szv;
  bool sz_saturated = false;
  szv = gte_clamp_epi32(raw2_sar12, _mm_setzero_si128(),
                        _mm_set1_epi32(0xFFFF), &sz_saturated);
  if (sz_saturated) {
    flag |= GTE_FLAG_SZ3;
  }

  alignas(16) s32 sza[4];
  alignas(16) s32 ir1a[4];
  alignas(16) s32 ir2a[4];
  _mm_store_si128((__m128i*)sza, szv);
  _mm_store_si128((__m128i*)ir1a, irv[0]);
  _mm_store_si128((__m128i*)ir2a, irv[1]);

  u32 h = gte->h & 0xFFFFu;
  u32 divs[3];
  divs[0] = gte_divide_impl(h, (u32)sza[0], &flag);
  divs[1] = gte_divide_impl(h, (u32)sza[1], &flag);
  divs[2] = gte_divide_impl(h, (u32)sza[2], &flag);

  s32 sx[3];
  s32 sy[3];
  for (u32 i = 0; i < 3; i++) {
    s64 x = (s64)(s32)gte->ofx + (s64)ir1a[i] * (s64)(s32)divs[i];
    clamp_mac0_flag(&flag, x);
    sx[i] = clamp_sxy_flag(&flag, 1, x >> 16);
    s64 y = (s64)(s32)gte->ofy + (s64)ir2a[i] * (s64)(s32)divs[i];
    clamp_mac0_flag(&flag, y);
    sy[i] = clamp_sxy_flag(&flag, 2, y >> 16);
  }

  gte->sxy[0][0] = (s16)sx[0];
  gte->sxy[0][1] = (s16)sy[0];
  gte->sxy[1][0] = (s16)sx[1];
  gte->sxy[1][1] = (s16)sy[1];
  gte->sxy[2][0] = (s16)sx[2];
  gte->sxy[2][1] = (s16)sy[2];

  u16 old_sz3 = gte->sz[3];
  gte->sz[0] = old_sz3;
  gte->sz[1] = (u16)sza[0];
  gte->sz[2] = (u16)sza[1];
  gte->sz[3] = (u16)sza[2];

  s32 mac1 = gte_lane2(macv[0]);
  s32 mac2 = gte_lane2(macv[1]);
  s32 mac3 = gte_lane2(macv[2]);
  s32 raw3 = gte_lane2(raw[2]);
  gte->mac[1] = mac1;
  gte->mac[2] = mac2;
  gte->mac[3] = mac3;
  gte->s_mac3 = raw3;
  gte->ir[1] = (s16)ir1a[2];
  gte->ir[2] = (s16)ir2a[2];
  gte->ir[3] = (s16)gte_lane2(irv[2]);

  s64 mac0 = (s64)gte->dqb + (s64)gte->dqa * (s64)(s32)divs[2];
  clamp_mac0_flag(&flag, mac0);
  gte->s_mac0 = mac0;
  gte->mac[0] = (s32)mac0;
  gte->ir[0] = (s16)clamp_ir0_flag(&flag, (s32)(mac0 >> 12));
  gte->flag = flag;
  return true;
}

// RTPS fast path: same bound as RTPT, but a single vertex can skip the
// per-term 44-bit range checks when the complete transform fits in range.
static bool gte_rtps_fast(Gte* gte) {
  s32 vx = gte->v[0].x;
  s32 vy = gte->v[0].y;
  s32 vz = gte->v[0].z;
  u64 vsum = (u64)gte_abs_s16((s16)vx) + (u64)gte_abs_s16((s16)vy) +
             (u64)gte_abs_s16((s16)vz);
  u64 bound = 0;
  for (u32 row = 0; row < 3; row++) {
    u64 m0 = gte_abs_s16(matrix_element(gte->rt, row * 3 + 0));
    u64 m1 = gte_abs_s16(matrix_element(gte->rt, row * 3 + 1));
    u64 m2 = gte_abs_s16(matrix_element(gte->rt, row * 3 + 2));
    s64 tr = gte->tr[row];
    u64 abs_tr = (u64)(tr < 0 ? -tr : tr);
    u64 max_m = m0 > m1 ? (m0 > m2 ? m0 : m2) : (m1 > m2 ? m1 : m2);
    u64 row_bound = (abs_tr << 12) + max_m * vsum;
    bound = row_bound > bound ? row_bound : bound;
  }
  if (bound > (u64)GTE_MAC_MAX) {
    return false;
  }

  s64 m1 = (s64)gte->tr[0] << 12;
  m1 += (s64)matrix_element(gte->rt, 0) * vx;
  m1 += (s64)matrix_element(gte->rt, 1) * vy;
  m1 += (s64)matrix_element(gte->rt, 2) * vz;
  s64 m2 = (s64)gte->tr[1] << 12;
  m2 += (s64)matrix_element(gte->rt, 3) * vx;
  m2 += (s64)matrix_element(gte->rt, 4) * vy;
  m2 += (s64)matrix_element(gte->rt, 5) * vz;
  s64 m3 = (s64)gte->tr[2] << 12;
  m3 += (s64)matrix_element(gte->rt, 6) * vx;
  m3 += (s64)matrix_element(gte->rt, 7) * vy;
  m3 += (s64)matrix_element(gte->rt, 8) * vz;

  s32 sf = gte->sf;
  gte->mac[1] = (s32)(m1 >> sf);
  gte->mac[2] = (s32)(m2 >> sf);
  gte->mac[3] = (s32)(m3 >> sf);
  gte->s_mac3 = m3;
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir3(gte, m3);

  gte->sz[0] = gte->sz[1];
  gte->sz[1] = gte->sz[2];
  gte->sz[2] = gte->sz[3];
  gte->sz[3] = (u16)clamp_sz3(gte, (s32)(m3 >> 12));

  u32 div = gte_divide(gte, gte->h & 0xFFFFu, gte->sz[3]);
  gte_sxy_shift(gte);
  gte->sxy[2][0] = (s16)clamp_sxy(
      gte, 1,
      clamp_mac0(gte, (s64)(s32)gte->ofx + (s64)gte->ir[1] * (s64)(s32)div) >>
          16);
  gte->sxy[2][1] = (s16)clamp_sxy(
      gte, 2,
      clamp_mac0(gte, (s64)(s32)gte->ofy + (s64)gte->ir[2] * (s64)(s32)div) >>
          16);

  s64 mac0 = clamp_mac0(gte, (s64)gte->dqb + (s64)gte->dqa * (s64)(s32)div);
  gte->mac[0] = (s32)mac0;
  gte->ir[0] = (s16)clamp_ir0(gte, (s32)(mac0 >> 12));
  return true;
}

static void gte_nclip(Gte* gte) {
  s64 value = (s64)gte->sxy[0][0] * ((s64)gte->sxy[1][1] - gte->sxy[2][1]);
  value += (s64)gte->sxy[1][0] * ((s64)gte->sxy[2][1] - gte->sxy[0][1]);
  value += (s64)gte->sxy[2][0] * ((s64)gte->sxy[0][1] - gte->sxy[1][1]);
  gte->mac[0] = (s32)clamp_mac0(gte, value);
}

static void gte_op(Gte* gte) {
  s64 rt11 = matrix_element(gte->rt, 0);
  s64 rt22 = matrix_element(gte->rt, 4);
  s64 rt33 = matrix_element(gte->rt, 8);

  gte->mac[1] = clamp_mac(gte, 1, rt22 * gte->ir[3] - rt33 * gte->ir[2]);
  gte->mac[2] = clamp_mac(gte, 2, rt33 * gte->ir[1] - rt11 * gte->ir[3]);
  gte->mac[3] = clamp_mac(gte, 3, rt11 * gte->ir[2] - rt22 * gte->ir[1]);

  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
}

static void gte_mvmva(Gte* gte) {
  s16 mx[9];
  if (gte->mx == 3) {
    // Hardware quirk: the reserved matrix is built from RGBC/IR0/RT.
    mx[0] = (s16) - ((s32)gte->rgbc.r << 4);
    mx[1] = (s16)((s32)gte->rgbc.r << 4);
    mx[2] = gte->ir[0];
    mx[3] = matrix_element(gte->rt, 2);
    mx[4] = matrix_element(gte->rt, 2);
    mx[5] = matrix_element(gte->rt, 2);
    mx[6] = matrix_element(gte->rt, 4);
    mx[7] = matrix_element(gte->rt, 4);
    mx[8] = matrix_element(gte->rt, 4);
  } else {
    s16 const(*source)[2] = gte->rt;
    if (gte->mx == 1) {
      source = gte->l;
    } else if (gte->mx == 2) {
      source = gte->lr;
    }
    for (u32 i = 0; i < 9; i++) {
      mx[i] = matrix_element(source, i);
    }
  }

  s64 vx;
  s64 vy;
  s64 vz;
  if (gte->v_sel == 3) {
    vx = gte->ir[1];
    vy = gte->ir[2];
    vz = gte->ir[3];
  } else {
    vx = gte->v[gte->v_sel].x;
    vy = gte->v[gte->v_sel].y;
    vz = gte->v[gte->v_sel].z;
  }

  s64 tx = 0;
  s64 ty = 0;
  s64 tz = 0;
  bool far_color = false;
  switch (gte->cv) {
  case 0:
    tx = gte->tr[0];
    ty = gte->tr[1];
    tz = gte->tr[2];
    break;
  case 1:
    tx = gte->bk[0];
    ty = gte->bk[1];
    tz = gte->bk[2];
    break;
  case 2:
    tx = gte->fc[0];
    ty = gte->fc[1];
    tz = gte->fc[2];
    far_color = true;
    break;
  default:
    break;
  }

  s64 m1;
  s64 m2;
  s64 m3;
  if (far_color) {
    // The far-color translation is not added correctly by the hardware,
    // but the overflow flags still reflect the full operation.
    m1 = check_mac(gte, 1, (s64)mx[1] * vy);
    m2 = check_mac(gte, 2, (s64)mx[4] * vy);
    m3 = check_mac(gte, 3, (s64)mx[7] * vy);
    m1 = check_mac(gte, 1, m1 + (s64)mx[2] * vz);
    m2 = check_mac(gte, 2, m2 + (s64)mx[5] * vz);
    m3 = check_mac(gte, 3, m3 + (s64)mx[8] * vz);

    (void)clamp_ir(gte, 1, clamp_mac(gte, 1, (tx << 12) + (s64)mx[0] * vx), 0);
    (void)clamp_ir(gte, 2, clamp_mac(gte, 2, (ty << 12) + (s64)mx[3] * vx), 0);
    (void)clamp_ir(gte, 3, clamp_mac(gte, 3, (tz << 12) + (s64)mx[6] * vx), 0);
  } else {
    m1 = check_mac(gte, 1, (tx << 12) + (s64)mx[0] * vx);
    m1 = check_mac(gte, 1, m1 + (s64)mx[1] * vy);
    m1 = check_mac(gte, 1, m1 + (s64)mx[2] * vz);

    m2 = check_mac(gte, 2, (ty << 12) + (s64)mx[3] * vx);
    m2 = check_mac(gte, 2, m2 + (s64)mx[4] * vy);
    m2 = check_mac(gte, 2, m2 + (s64)mx[5] * vz);

    m3 = check_mac(gte, 3, (tz << 12) + (s64)mx[6] * vx);
    m3 = check_mac(gte, 3, m3 + (s64)mx[7] * vy);
    m3 = check_mac(gte, 3, m3 + (s64)mx[8] * vz);
  }

  gte->mac[1] = clamp_mac(gte, 1, m1);
  gte->mac[2] = clamp_mac(gte, 2, m2);
  gte->mac[3] = clamp_mac(gte, 3, m3);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
}

static void gte_ncs(Gte* gte) {
  (void)gte_apply_light(gte, 0);
  (void)gte_apply_color_matrix(gte);
  gte_write_color_fifo(gte);
}

static void gte_nct(Gte* gte) {
  for (u32 vector = 0; vector < 3; vector++) {
    (void)gte_apply_light(gte, vector);
    (void)gte_apply_color_matrix(gte);
    gte_write_color_fifo(gte);
  }
}

static void gte_nccs(Gte* gte) {
  (void)gte_apply_light(gte, 0);
  (void)gte_apply_color_matrix(gte);
  (void)gte_apply_primary(gte);
  gte_write_color_fifo(gte);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
}

static void gte_ncct(Gte* gte) {
  for (u32 vector = 0; vector < 3; vector++) {
    (void)gte_apply_light(gte, vector);
    (void)gte_apply_color_matrix(gte);
    (void)gte_apply_primary(gte);
    gte_write_color_fifo(gte);
    gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
    gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
    gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
  }
}

static void gte_ncds(Gte* gte) {
  (void)gte_apply_light(gte, 0);
  (void)gte_apply_color_matrix(gte);
  GteVec3 mac = gte_apply_primary(gte);
  gte_apply_depth_cue(gte, mac);
  gte_write_color_fifo(gte);
}

static void gte_ncdt(Gte* gte) {
  for (u32 vector = 0; vector < 3; vector++) {
    (void)gte_apply_light(gte, vector);
    (void)gte_apply_color_matrix(gte);
    GteVec3 mac = gte_apply_primary(gte);
    gte_apply_depth_cue(gte, mac);
    gte_write_color_fifo(gte);
  }
}

static void gte_cc(Gte* gte) {
  (void)gte_apply_color_matrix(gte);
  (void)gte_apply_primary(gte);
  gte_write_color_fifo(gte);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
}

static void gte_cdp(Gte* gte) {
  (void)gte_apply_color_matrix(gte);
  GteVec3 mac = gte_apply_primary(gte);
  gte_apply_depth_cue(gte, mac);
  gte_write_color_fifo(gte);
}

static void gte_dcpl(Gte* gte) {
  GteVec3 mac = gte_apply_primary(gte);
  gte_apply_depth_cue(gte, mac);
  gte_write_color_fifo(gte);
}

static void gte_dpcs(Gte* gte) {
  GteVec3 mac;
  mac.x = (s64)gte->rgbc.r << 16;
  mac.y = (s64)gte->rgbc.g << 16;
  mac.z = (s64)gte->rgbc.b << 16;
  gte_apply_depth_cue(gte, mac);
  gte_write_color_fifo(gte);
}

static void gte_dpct(Gte* gte) {
  for (u32 i = 0; i < 3; i++) {
    // DPCT reads R,G,B from RGB0 (the bottom of the color FIFO) but CODE
    // from RGBC.
    GteVec3 mac;
    mac.x = (s64)gte->rgb[0].r << 16;
    mac.y = (s64)gte->rgb[0].g << 16;
    mac.z = (s64)gte->rgb[0].b << 16;
    gte_apply_depth_cue(gte, mac);
    gte_write_color_fifo(gte);
  }
}

static void gte_intpl(Gte* gte) {
  GteVec3 mac;
  mac.x = (s64)gte->ir[1] << 12;
  mac.y = (s64)gte->ir[2] << 12;
  mac.z = (s64)gte->ir[3] << 12;
  gte_apply_depth_cue(gte, mac);
  gte_write_color_fifo(gte);
}

static void gte_gpf(Gte* gte) {
  gte->mac[1] = clamp_mac(gte, 1, (s64)gte->ir[0] * gte->ir[1]);
  gte->mac[2] = clamp_mac(gte, 2, (s64)gte->ir[0] * gte->ir[2]);
  gte->mac[3] = clamp_mac(gte, 3, (s64)gte->ir[0] * gte->ir[3]);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
  gte_write_color_fifo(gte);
}

static void gte_gpl(Gte* gte) {
  gte->mac[1] = clamp_mac(
      gte, 1, ((s64)gte->mac[1] << gte->sf) + (s64)gte->ir[0] * gte->ir[1]);
  gte->mac[2] = clamp_mac(
      gte, 2, ((s64)gte->mac[2] << gte->sf) + (s64)gte->ir[0] * gte->ir[2]);
  gte->mac[3] = clamp_mac(
      gte, 3, ((s64)gte->mac[3] << gte->sf) + (s64)gte->ir[0] * gte->ir[3]);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
  gte_write_color_fifo(gte);
}

static void gte_avsz3(Gte* gte) {
  s64 average = (s64)gte->zsf3 * ((s32)gte->sz[1] + gte->sz[2] + gte->sz[3]);
  gte->mac[0] = (s32)clamp_mac0(gte, average);
  gte->otz = (u16)clamp_sz3(gte, (s32)(average >> 12));
}

static void gte_avsz4(Gte* gte) {
  s64 average =
      (s64)gte->zsf4 * ((s32)gte->sz[0] + gte->sz[1] + gte->sz[2] + gte->sz[3]);
  gte->mac[0] = (s32)clamp_mac0(gte, average);
  gte->otz = (u16)clamp_sz3(gte, (s32)(average >> 12));
}

static void gte_sqr(Gte* gte) {
  gte->mac[1] = clamp_mac(gte, 1, (s64)gte->ir[1] * gte->ir[1]);
  gte->mac[2] = clamp_mac(gte, 2, (s64)gte->ir[2] * gte->ir[2]);
  gte->mac[3] = clamp_mac(gte, 3, (s64)gte->ir[3] * gte->ir[3]);
  gte->ir[1] = (s16)clamp_ir(gte, 1, gte->mac[1], gte->lm);
  gte->ir[2] = (s16)clamp_ir(gte, 2, gte->mac[2], gte->lm);
  gte->ir[3] = (s16)clamp_ir(gte, 3, gte->mac[3], gte->lm);
}

void gte_reset(Gte* gte) { mem_zero(gte, (iz)sizeof(*gte)); }

constexpr GteRegAccess gte_stored_access(u16 offset, u8 size, bool sign) {
  return {
      .offset = offset,
      .size = size,
      .sign = sign,
      .read = GteRegRead::Stored,
      .write = GteRegWrite::Stored,
  };
}

constexpr GteRegAccess gte_read_irgb_access(u16 offset, GteRegWrite write) {
  return {
      .offset = offset,
      .size = 2,
      .sign = false,
      .read = GteRegRead::Irgb,
      .write = write,
  };
}

constexpr GteRegAccess gte_write_only_access(u16 offset, u8 size,
                                             GteRegWrite write) {
  return {
      .offset = offset,
      .size = size,
      .sign = false,
      .read = GteRegRead::Stored,
      .write = write,
  };
}

static constexpr GteRegAccess GTE_DATA_REGS[32] = {
    gte_stored_access((u16)offsetof(Gte, v) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, v) + 4, 2, true),
    gte_stored_access((u16)offsetof(Gte, v) + 6, 4, false),
    gte_stored_access((u16)offsetof(Gte, v) + 10, 2, true),
    gte_stored_access((u16)offsetof(Gte, v) + 12, 4, false),
    gte_stored_access((u16)offsetof(Gte, v) + 16, 2, true),
    gte_stored_access((u16)offsetof(Gte, rgbc), 4, false),
    gte_stored_access((u16)offsetof(Gte, otz), 2, false),
    gte_stored_access((u16)offsetof(Gte, ir) + 0, 2, true),
    gte_stored_access((u16)offsetof(Gte, ir) + 2, 2, true),
    gte_stored_access((u16)offsetof(Gte, ir) + 4, 2, true),
    gte_stored_access((u16)offsetof(Gte, ir) + 6, 2, true),
    gte_stored_access((u16)offsetof(Gte, sxy) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, sxy) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, sxy) + 8, 4, false),
    gte_write_only_access((u16)offsetof(Gte, sxy) + 8, 4, GteRegWrite::SxyFifo),
    gte_stored_access((u16)offsetof(Gte, sz) + 0, 2, false),
    gte_stored_access((u16)offsetof(Gte, sz) + 2, 2, false),
    gte_stored_access((u16)offsetof(Gte, sz) + 4, 2, false),
    gte_stored_access((u16)offsetof(Gte, sz) + 6, 2, false),
    gte_stored_access((u16)offsetof(Gte, rgb) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, rgb) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, rgb) + 8, 4, false),
    gte_stored_access((u16)offsetof(Gte, res1), 4, false),
    gte_stored_access((u16)offsetof(Gte, mac) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, mac) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, mac) + 8, 4, false),
    gte_stored_access((u16)offsetof(Gte, mac) + 12, 4, false),
    gte_read_irgb_access((u16)offsetof(Gte, irgb), GteRegWrite::Irgb),
    gte_read_irgb_access((u16)offsetof(Gte, irgb), GteRegWrite::None),
    gte_write_only_access((u16)offsetof(Gte, lzcs), 4, GteRegWrite::Lzcs),
    gte_write_only_access((u16)offsetof(Gte, lzcr), 4, GteRegWrite::None),
};

static constexpr GteRegAccess GTE_CONTROL_REGS[32] = {
    gte_stored_access((u16)offsetof(Gte, rt) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, rt) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, rt) + 8, 4, false),
    gte_stored_access((u16)offsetof(Gte, rt) + 12, 4, false),
    gte_stored_access((u16)offsetof(Gte, rt) + 16, 2, true),
    gte_stored_access((u16)offsetof(Gte, tr) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, tr) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, tr) + 8, 4, false),
    gte_stored_access((u16)offsetof(Gte, l) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, l) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, l) + 8, 4, false),
    gte_stored_access((u16)offsetof(Gte, l) + 12, 4, false),
    gte_stored_access((u16)offsetof(Gte, l) + 16, 2, true),
    gte_stored_access((u16)offsetof(Gte, bk) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, bk) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, bk) + 8, 4, false),
    gte_stored_access((u16)offsetof(Gte, lr) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, lr) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, lr) + 8, 4, false),
    gte_stored_access((u16)offsetof(Gte, lr) + 12, 4, false),
    gte_stored_access((u16)offsetof(Gte, lr) + 16, 2, true),
    gte_stored_access((u16)offsetof(Gte, fc) + 0, 4, false),
    gte_stored_access((u16)offsetof(Gte, fc) + 4, 4, false),
    gte_stored_access((u16)offsetof(Gte, fc) + 8, 4, false),
    gte_stored_access((u16)offsetof(Gte, ofx), 4, false),
    gte_stored_access((u16)offsetof(Gte, ofy), 4, false),
    gte_stored_access((u16)offsetof(Gte, h), 2, true),
    gte_stored_access((u16)offsetof(Gte, dqa), 2, true),
    gte_stored_access((u16)offsetof(Gte, dqb), 4, false),
    gte_stored_access((u16)offsetof(Gte, zsf3), 2, true),
    gte_stored_access((u16)offsetof(Gte, zsf4), 2, true),
    {
        .offset = (u16)offsetof(Gte, flag),
        .size = 4,
        .sign = false,
        .read = GteRegRead::Flag,
        .write = GteRegWrite::Flag,
    },
};

GteRegAccess const* gte_data_access(u32 reg) {
  return reg < 32u ? &GTE_DATA_REGS[reg] : nullptr;
}

GteRegAccess const* gte_control_access(u32 reg) {
  return reg >= 32u && reg < 64u ? &GTE_CONTROL_REGS[reg - 32u] : nullptr;
}

static u32 gte_read_stored(Gte const* gte, GteRegAccess const* access) {
  u8 const* p = (u8 const*)gte + access->offset;
  if (access->size == 4) {
    u32 value;
    mem_copy(&value, p, (iz)sizeof(value));
    return value;
  }
  u16 half;
  mem_copy(&half, p, (iz)sizeof(half));
  return access->sign ? (u32)(s32)(s16)half : (u32)half;
}

static void gte_write_stored(Gte* gte, GteRegAccess const* access, u32 value) {
  u8* p = (u8*)gte + access->offset;
  if (access->size == 4) {
    mem_copy(p, &value, (iz)sizeof(value));
  } else {
    u16 half = (u16)value;
    mem_copy(p, &half, (iz)sizeof(half));
  }
}

u32 gte_read_data(Gte* gte, u32 reg) {
  GteRegAccess const* access = gte_data_access(reg);
  if (access == nullptr) {
    return 0;
  }
  if (access->read == GteRegRead::Irgb) {
    return irgb_value(gte);
  }
  return gte_read_stored(gte, access);
}

void gte_write_data(Gte* gte, u32 reg, u32 value) {
  GteRegAccess const* access = gte_data_access(reg);
  if (access == nullptr) {
    return;
  }
  switch (access->write) {
  case GteRegWrite::None:
    break;
  case GteRegWrite::Stored:
    gte_write_stored(gte, access, value);
    // Keep the wider intermediates used by the next command in step with
    // what software wrote to MAC0/MAC3.
    if (reg == 24) {
      gte->s_mac0 = gte->mac[0];
    } else if (reg == 27) {
      gte->s_mac3 = gte->mac[3];
    }
    break;
  case GteRegWrite::SxyFifo: {
    sxy_write(gte, 3, value);
    s16* sxy = &gte->sxy[0][0];
    sxy[0] = sxy[2];
    sxy[1] = sxy[3];
    sxy[2] = sxy[4];
    sxy[3] = sxy[5];
    sxy[4] = sxy[6];
    sxy[5] = sxy[7];
    break;
  }
  case GteRegWrite::Irgb:
    gte->irgb = (u16)(value & 0x7FFFu);
    gte->ir[1] = (s16)((gte->irgb & 0x1Fu) * 0x80u);
    gte->ir[2] = (s16)(((gte->irgb >> 5) & 0x1Fu) * 0x80u);
    gte->ir[3] = (s16)(((gte->irgb >> 10) & 0x1Fu) * 0x80u);
    break;
  case GteRegWrite::Lzcs:
    gte->lzcs = (s32)value;
    if (value == 0 || value == 0xFFFFFFFFu) {
      gte->lzcr = 32;
    } else if ((value & 0x80000000u) != 0) {
      gte->lzcr = (s32)count_leading_zeroes_32(~value);
    } else {
      gte->lzcr = (s32)count_leading_zeroes_32(value);
    }
    break;
  case GteRegWrite::Flag:
    break;
  }
}

u32 gte_read_control(Gte* gte, u32 reg) {
  GteRegAccess const* access = gte_control_access(reg);
  if (access == nullptr) {
    return 0;
  }
  if (access->read == GteRegRead::Flag) {
    u32 flag = gte->flag & 0x7FFFF000u;
    if ((gte->flag & 0x7F87E000u) != 0) {
      flag |= 0x80000000u;
    }
    return flag;
  }
  return gte_read_stored(gte, access);
}

void gte_write_control(Gte* gte, u32 reg, u32 value) {
  GteRegAccess const* access = gte_control_access(reg);
  if (access == nullptr) {
    return;
  }
  if (access->write == GteRegWrite::Flag) {
    gte->flag = value & 0x7FFFF000u;
    return;
  }
  gte_write_stored(gte, access, value);
}

// COP2 command-word fields. ps1_docs/cpu/gte/geometrytransformationenginegte.md
union GteCommandBits {
  u32 value;
  BitField<0, 6, u32> opcode;
  BitField<10, 1, u32> lm;
  BitField<13, 2, u32> cv;
  BitField<15, 2, u32> v_sel;
  BitField<17, 2, u32> mx;
  BitField<19, 1, u32> sf;
};

void gte_execute(Gte* gte, u32 command) {
  GteCommandBits cmd;
  cmd.value = command;
  gte->lm = cmd.lm ? 1 : 0;
  gte->sf = cmd.sf ? 12 : 0;
  gte->mx = (s32)(u32)cmd.mx;
  gte->v_sel = (s32)(u32)cmd.v_sel;
  gte->cv = (s32)(u32)cmd.cv;
  gte->flag = 0;

  switch ((u32)cmd.opcode) {
  case 0x01:
    if (!gte_rtps_fast(gte)) {
      gte_rtp(gte, 0, true);
    }
    break;
  case 0x06:
    gte_nclip(gte);
    break;
  case 0x0C:
    gte_op(gte);
    break;
  case 0x10:
    gte_dpcs(gte);
    break;
  case 0x11:
    gte_intpl(gte);
    break;
  case 0x12:
    gte_mvmva(gte);
    break;
  case 0x13:
    gte_ncds(gte);
    break;
  case 0x14:
    gte_cdp(gte);
    break;
  case 0x16:
    gte_ncdt(gte);
    break;
  case 0x1B:
    gte_nccs(gte);
    break;
  case 0x1C:
    gte_cc(gte);
    break;
  case 0x1E:
    gte_ncs(gte);
    break;
  case 0x20:
    gte_nct(gte);
    break;
  case 0x28:
    gte_sqr(gte);
    break;
  case 0x29:
    gte_dcpl(gte);
    break;
  case 0x2A:
    gte_dpct(gte);
    break;
  case 0x2D:
    gte_avsz3(gte);
    break;
  case 0x2E:
    gte_avsz4(gte);
    break;
  case 0x30:
    if (!gte_rtpt_fast(gte)) {
      gte_rtp(gte, 0, false);
      gte_rtp(gte, 1, false);
      gte_rtp(gte, 2, true);
    }
    break;
  case 0x3D:
    gte_gpf(gte);
    break;
  case 0x3E:
    gte_gpl(gte);
    break;
  case 0x3F:
    gte_ncct(gte);
    break;
  default:
    // Reserved command numbers are ignored.
    break;
  }
}

// ps1_docs/cpu/gte/geometrytransformationenginegte.md, command list.
u32 gte_command_cycles(u32 command) {
  GteCommandBits cmd;
  cmd.value = command;
  switch ((u32)cmd.opcode) {
  case 0x01:
    return 15; // RTPS
  case 0x06:
    return 8; // NCLIP
  case 0x0C:
    return 6; // OP
  case 0x10:
    return 8; // DPCS
  case 0x11:
    return 8; // INTPL
  case 0x12:
    return 8; // MVMVA
  case 0x13:
    return 19; // NCDS
  case 0x14:
    return 13; // CDP
  case 0x16:
    return 44; // NCDT
  case 0x1B:
    return 17; // NCCS
  case 0x1C:
    return 11; // CC
  case 0x1E:
    return 14; // NCS
  case 0x20:
    return 30; // NCT
  case 0x28:
    return 5; // SQR
  case 0x29:
    return 8; // DCPL
  case 0x2A:
    return 17; // DPCT
  case 0x2D:
    return 5; // AVSZ3
  case 0x2E:
    return 6; // AVSZ4
  case 0x30:
    return 23; // RTPT
  case 0x3D:
    return 5; // GPF
  case 0x3E:
    return 5; // GPL
  case 0x3F:
    return 39; // NCCT
  default:
    return 1;
  }
}
