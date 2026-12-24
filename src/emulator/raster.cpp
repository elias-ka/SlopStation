#include "raster.h"

#include "color.h"

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif
#if defined(_MSC_VER)
#include <intrin.h>
#endif

// The rasterizer targets the hardware frame buffer directly.
// ps1_docs/gpu/video-memory-vram.md
inline constexpr s32 RASTER_WIDTH = 1024;
inline constexpr s32 RASTER_HEIGHT = 512;

// ps1_docs/gpu/misc.md: 24-bit to 15-bit dither offsets, indexed by (y & 3, x &
// 3).
static const s8 DITHER[16] = {
    -4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2,
};

// GP0(E1) DFE: with the field drawn at half rate (DFE=0 in 480i), a row whose
// parity matches GPUSTAT.31 is skipped. ps1_docs/gpu/misc.md
struct RowFilter {
  bool all_rows;
  u8 field_bit;
};

static inline RowFilter make_row_filter(RasterState const* state) {
  return RowFilter{state->dfe != 0 || state->interlace == 0, state->field_bit};
}

static inline bool row_enabled(RowFilter const& filter, s32 y) {
  return filter.all_rows || ((y & 1) != filter.field_bit);
}

struct RasterVertexEx {
  s32 x;
  s32 y;
  s32 u;
  s32 v;
  u8 r;
  u8 g;
  u8 b;
};

struct Triangle {
  RasterVertexEx verts[3];
  s32 denom;
  s32 gr_dx;
  s32 gg_dx;
  s32 gb_dx;
  s32 gr_dy;
  s32 gg_dy;
  s32 gb_dy;
  // Texture gradients are 16.16 texels per pixel. The wider fraction keeps the
  // truncation error from reaching a texel boundary across a span; s64 because
  // a near-degenerate sliver can produce a gradient beyond 32-bit 16.16.
  s64 gu_dx;
  s64 gv_dx;
  s64 gu_dy;
  s64 gv_dy;
  // Exact 16.16 texture coordinate at the triangle's top-left corner. The
  // truncated gradients accumulate their error from that corner, matching the
  // hardware span walker, which grows the error from the top scanline and the
  // left edge instead of from the primitive's first vertex.
  s64 gu_origin;
  s64 gv_origin;
  s32 x_min;
  s32 y_min;
};

// One directed triangle edge advanced by one scanline at a time. The edge's
// boundary x coordinate is kept as an exact floor-quotient pair (q + rem/den),
// so each scanline needs only an add and a conditional carry instead of
// division or repeated per-pixel coverage tests.
struct ScanEdge {
  s32 q;
  s32 rem;
  s32 step_q;
  s32 step_rem;
  s32 den;
  bool upper;
};

inline constexpr s32 RASTER_S32_MIN = (s32)0x80000000u;
inline constexpr s32 RASTER_S32_MAX = (s32)0x7FFFFFFFu;

static inline void floor_divmod(s64 num, s32 den, s32* q, s32* rem) {
  // Edge coordinates are validated to a 1023x511 span before setup, so the
  // interpolated numerator fits 32-bit; keep the checked 64-bit fallback for
  // any future caller that reaches outside that bound.
  if (num >= (s64)RASTER_S32_MIN && num <= (s64)RASTER_S32_MAX) {
    s32 n = (s32)num;
    s32 quotient = n / den;
    s32 remainder = n % den;
    if (remainder < 0) {
      remainder += den;
      quotient--;
    }
    *q = quotient;
    *rem = remainder;
    return;
  }
  s64 quotient = num / den;
  s64 remainder = num % den;
  if (remainder < 0) {
    remainder += den;
    quotient--;
  }
  *q = (s32)quotient;
  *rem = (s32)remainder;
}

// Exact reciprocal-multiply division for the fixed denominator shared by all
// triangle gradients. The original signed `/` remains the fallback for inputs
// outside the proven range or hosts without a 64x64->128 multiply.
struct ExactDiv {
  s32 denom;
  u32 abs_denom;
  u64 magic;
  bool negative;
};

static inline u64 mul_hi_u64(u64 a, u64 b) {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
  return __umulh(a, b);
#elif defined(__SIZEOF_INT128__)
  return (u64)(((__uint128_t)a * (__uint128_t)b) >> 64);
#else
  (void)a;
  (void)b;
  return 0;
#endif
}

static inline ExactDiv make_exact_div(s32 denom) {
  ExactDiv div{};
  div.denom = denom;
  div.negative = denom < 0;
  u32 abs_denom = (u32)(denom < 0 ? -denom : denom);
  div.abs_denom = abs_denom;
  if (abs_denom > 1) {
    div.magic = ~(u64)0 / (u64)abs_denom + 1u;
  }
  return div;
}

static inline s64 exact_div_trunc(ExactDiv const& div, s64 num) {
#if (defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))) ||           \
    defined(__SIZEOF_INT128__)
  // Reachable triangle gradient/plane numerators are well below 2^62.
  constexpr s64 SAFE_LIMIT = (s64)1 << 62;
  if (num > -SAFE_LIMIT && num < SAFE_LIMIT && div.abs_denom != 0) {
    bool neg = (num < 0) != div.negative;
    u64 mag = num < 0 ? (u64)(-(num + 1)) + 1u : (u64)num;
    u64 q;
    if (div.abs_denom == 1) {
      q = mag;
    } else {
      q = mul_hi_u64(mag, div.magic);
      u64 const prod = q * (u64)div.abs_denom;
      if (prod > mag) {
        q--;
      }
    }
    s64 signed_q = (s64)q;
    return neg ? -signed_q : signed_q;
  }
#endif
  return num / (s64)div.denom;
}

static void setup_scan_edge(RasterVertexEx const& a, RasterVertexEx const& b,
                            s32 y_begin, ScanEdge* edge) {
  s32 dx = b.x - a.x;
  s32 dy = b.y - a.y;
  s32 den = dy > 0 ? dy : -dy;
  s32 slope = dy > 0 ? dx : -dx;
  s64 num = (s64)a.x * den + (s64)slope * (y_begin - a.y);
  s32 q;
  s32 rem;
  floor_divmod(num, den, &q, &rem);
  s32 step_q;
  s32 step_rem;
  floor_divmod(slope, den, &step_q, &step_rem);
  edge->q = q;
  edge->rem = rem;
  edge->step_q = step_q;
  edge->step_rem = step_rem;
  edge->den = den;
  edge->upper = dy > 0;
}

// Clips the scan range for horizontal edges and fills the non-horizontal edge
// walkers. Returns false if a horizontal edge rejects every row.
static bool setup_scan_edges(RasterVertexEx const* v, s32* y_begin, s32* y_end,
                             ScanEdge* edges, s32* edge_count) {
  // Horizontal edges depend only on y. A left-to-right edge is a top edge and
  // includes its row; a right-to-left edge is a bottom edge and excludes it.
  for (iz i = 0; i < 3; i++) {
    RasterVertexEx const& a = v[i];
    RasterVertexEx const& b = v[(i + 1) % 3];
    if (b.y != a.y) {
      continue;
    }
    if (b.x > a.x) {
      if (*y_begin < a.y) {
        *y_begin = a.y;
      }
    } else {
      if (*y_end >= a.y) {
        *y_end = a.y - 1;
      }
    }
    if (*y_begin > *y_end) {
      return false;
    }
  }
  *edge_count = 0;
  for (iz i = 0; i < 3; i++) {
    RasterVertexEx const& a = v[i];
    RasterVertexEx const& b = v[(i + 1) % 3];
    if (b.y == a.y) {
      continue;
    }
    setup_scan_edge(a, b, *y_begin, &edges[(*edge_count)++]);
  }
  return true;
}

static inline void advance_scan_edge(ScanEdge* edge) {
  s32 rem = edge->rem + edge->step_rem;
  s32 q = edge->q + edge->step_q;
  if (rem >= edge->den) {
    rem -= edge->den;
    q++;
  }
  edge->q = q;
  edge->rem = rem;
}

struct TextureInfo {
  u16 const* vram;
  s32 page_x;
  s32 page_y;
  s32 clut_x;
  s32 clut_y;
  // Derived from the mask and offset pair in make_texture.
  u32 mask_u{};
  u32 mask_v{};
  u32 or_u{};
  u32 or_v{};
  u32 depth;
  bool window{};
};

// One scanline worth of rasterizer state. Textured spans use the texture
// fields; untextured spans ignore them.
struct SpanParams {
  // Per-scanline fields are rewritten on every row of a span.
  u16* dst{};
  s32 count{};
  s32 x{};
  s32 y{};
  bool flat{};
  bool dither{};
  bool semi{};
  bool mask_set;
  bool mask_check;
  u32 semi_mode;
  s32 r{};
  s32 g{};
  s32 b{};
  s32 dr{};
  s32 dg{};
  s32 db{};
  TextureInfo tex{};
  // Pre-shaded palette for flat textured spans (bit 16 marks transparent
  // texels). Null when the primitive uses dithering or no palette was built.
  u32 const* flat_palette{};
  // Per-channel modulation table for flat textured spans: 3 x 32 bytes
  // mapping a 5-bit texel channel to its 8-bit modulated value.
  u8 const* shade_lut{};
  bool raw;
  bool scalar_reference;
  // False when the primitive's destination bounding box overlaps the texture
  // or live-CLUT rows it samples, so 4bpp/8bpp Gouraud spans stay scalar and
  // preserve per-write VRAM feedback ordering.
  bool gouraud_vector_ok{true};
  s64 u{};
  s64 v{};
  s64 du{};
  s64 dv{};
  u16* tag_dst{};
  u16 tag;
};

using SpanWriter = void (*)(SpanParams const&);

static inline s32 clamp_s32(s32 value, s32 lo, s32 hi) {
  return value < lo ? lo : (value > hi ? hi : value);
}

static inline u32 clamp_u8(s32 value) { return (u32)clamp_s32(value, 0, 255); }

static inline s32 min_s32(s32 a, s32 b) { return a < b ? a : b; }

static inline s32 max_s32(s32 a, s32 b) { return a > b ? a : b; }

static u32 effective_tpage(RasterState const* state, RasterPrim const* prim) {
  if ((prim->flags & PRIM_TEXTURED) && prim->kind != PrimKind::Rect) {
    // Textured polygons take the page base, semi mode, and depth from the
    // packet attribute; dither and flips stay in the draw-mode register.
    // ps1_docs/gpu/rendering-attributes.md
    return (state->tpage.value & ~0x1FFu) | ((u32)prim->tpage & 0x1FFu);
  }
  return state->tpage.value;
}

union ClutBits {
  u16 value;
  BitField<0, 6, u16> clut_x;
  BitField<6, 9, u16> clut_y;
};

static TextureInfo make_texture(u16 const* vram, u32 tpage, u16 clut,
                                u32 tex_window) {
  TpageBits tpage_bits;
  tpage_bits.value = tpage;
  TexWindowBits window_bits;
  window_bits.value = tex_window;
  ClutBits clut_bits;
  clut_bits.value = clut;
  u32 const mask_x = (u32)window_bits.mask_x;
  u32 const mask_y = (u32)window_bits.mask_y;
  u32 const offset_x = (u32)window_bits.offset_x;
  u32 const offset_y = (u32)window_bits.offset_y;
  TextureInfo tex{
      .vram = vram,
      .page_x = (s32)((u32)tpage_bits.page_x * 64),
      .page_y = (s32)((u32)tpage_bits.page_y * 256),
      .clut_x = (s32)((u32)clut_bits.clut_x * 16),
      .clut_y = (s32)((u32)clut_bits.clut_y),
      .depth = (u32)tpage_bits.color_depth,
  };
  // The window runs in 8-pixel units. Fold the mask/offset pair once per
  // primitive instead of recomputing it for every texel.
  tex.mask_u = ~(mask_x * 8u);
  tex.mask_v = ~(mask_y * 8u);
  tex.or_u = (offset_x & mask_x) * 8u;
  tex.or_v = (offset_y & mask_y) * 8u;
  tex.window = mask_x != 0 || mask_y != 0 || offset_x != 0 || offset_y != 0;
  return tex;
}

// ps1_docs/gpu/rendering-attributes.md: texture window mask/offset in 8-pixel
// units, followed by per-axis VRAM wrapping.
template <bool Window>
static inline u16 sample_texel_4bpp_cached(TextureInfo const& tex,
                                           u16 const* clut, s32 u, s32 v) {
  u &= 0xFF;
  v &= 0xFF;
  if constexpr (Window) {
    u = (s32)(((u32)u & tex.mask_u) | tex.or_u);
    v = (s32)(((u32)v & tex.mask_v) | tex.or_v);
  }
  s32 ty = (tex.page_y + v) & (RASTER_HEIGHT - 1);
  u8 const* row = (u8 const*)(tex.vram + (iz)ty * RASTER_WIDTH);
  s32 byte_off = (2 * tex.page_x + (u >> 1)) & (2 * RASTER_WIDTH - 1);
  u8 byte = row[byte_off];
  u32 index = (u & 1) ? (u32)(byte >> 4) : (u32)(byte & 0xF);
  return clut[index];
}

// Palette-backed sampling skips the CLUT lookup: these return the palette
// index only. The wrapping and window rules match the texel samplers above.
template <bool Window>
static inline u32 sample_index_4bpp(TextureInfo const& tex, s32 u, s32 v) {
  u &= 0xFF;
  v &= 0xFF;
  if constexpr (Window) {
    u = (s32)(((u32)u & tex.mask_u) | tex.or_u);
    v = (s32)(((u32)v & tex.mask_v) | tex.or_v);
  }
  s32 ty = (tex.page_y + v) & (RASTER_HEIGHT - 1);
  u8 const* row = (u8 const*)(tex.vram + (iz)ty * RASTER_WIDTH);
  s32 byte_off = (2 * tex.page_x + (u >> 1)) & (2 * RASTER_WIDTH - 1);
  u8 byte = row[byte_off];
  return (u & 1) ? (u32)(byte >> 4) : (u32)(byte & 0xFu);
}

template <bool Window>
static inline u32 sample_index_8bpp(TextureInfo const& tex, s32 u, s32 v) {
  s32 x = u & 0xFF;
  s32 y = v & 0xFF;
  if constexpr (Window) {
    x = (s32)(((u32)x & tex.mask_u) | tex.or_u);
    y = (s32)(((u32)y & tex.mask_v) | tex.or_v);
  }
  s32 ty = (tex.page_y + y) & (RASTER_HEIGHT - 1);
  u8 const* row = (u8 const*)(tex.vram + (iz)ty * RASTER_WIDTH);
  s32 byte_off = (2 * tex.page_x + x) & (2 * RASTER_WIDTH - 1);
  return (u32)row[byte_off];
}

// Palette-index sampling paired with the halfword VRAM address read, for
// destination-feedback detection in the vectorized palette span walkers.
template <u32 Depth, bool Window>
static inline u32 sample_index_with_addr(TextureInfo const& tex, s32 u, s32 v,
                                         u32* read_addr) {
  s32 x = u & 0xFF;
  s32 y = v & 0xFF;
  if constexpr (Window) {
    x = (s32)(((u32)x & tex.mask_u) | tex.or_u);
    y = (s32)(((u32)y & tex.mask_v) | tex.or_v);
  }
  s32 ty = (tex.page_y + y) & (RASTER_HEIGHT - 1);
  u8 const* row = (u8 const*)(tex.vram + (iz)ty * RASTER_WIDTH);
  s32 byte_off;
  if constexpr (Depth == 0) {
    byte_off = (2 * tex.page_x + (x >> 1)) & (2 * RASTER_WIDTH - 1);
  } else {
    byte_off = (2 * tex.page_x + x) & (2 * RASTER_WIDTH - 1);
  }
  *read_addr = (u32)((iz)ty * RASTER_WIDTH + (byte_off >> 1));
  u8 byte = row[byte_off];
  if constexpr (Depth == 0) {
    return (x & 1) ? (u32)(byte >> 4) : (u32)(byte & 0xFu);
  } else {
    return (u32)byte;
  }
}

// Like the texel samplers, but also reports the VRAM halfword addresses read
// for the texture word and (when applicable) the live CLUT entry. The
// vectorized Gouraud path uses them to detect same-batch destination feedback.
template <u32 Depth, bool Window>
static inline u16
sample_texel_with_addr(TextureInfo const& tex, u16 const* clut, s32 u, s32 v,
                       u32* read_tex_addr, u32* read_clut_addr) {
  u &= 0xFF;
  v &= 0xFF;
  if constexpr (Window) {
    u = (s32)(((u32)u & tex.mask_u) | tex.or_u);
    v = (s32)(((u32)v & tex.mask_v) | tex.or_v);
  }
  u32 taddr;
  u32 caddr = 0xFFFFFFFFu;
  u16 texel;
  if constexpr (Depth == 0) {
    s32 ty = (tex.page_y + v) & (RASTER_HEIGHT - 1);
    u8 const* row = (u8 const*)(tex.vram + (iz)ty * RASTER_WIDTH);
    s32 byte_off = (2 * tex.page_x + (u >> 1)) & (2 * RASTER_WIDTH - 1);
    taddr = (u32)((iz)ty * RASTER_WIDTH + (byte_off >> 1));
    u8 byte = row[byte_off];
    u32 index = (u & 1) ? (u32)(byte >> 4) : (u32)(byte & 0xF);
    texel = clut[index];
  } else if constexpr (Depth == 1) {
    s32 ty = (tex.page_y + v) & (RASTER_HEIGHT - 1);
    u8 const* row = (u8 const*)(tex.vram + (iz)ty * RASTER_WIDTH);
    s32 byte_off = (2 * tex.page_x + u) & (2 * RASTER_WIDTH - 1);
    taddr = (u32)((iz)ty * RASTER_WIDTH + (byte_off >> 1));
    u32 index = (u32)row[byte_off];
    s32 cx = (tex.clut_x + (s32)index) & (RASTER_WIDTH - 1);
    s32 cy = tex.clut_y & (RASTER_HEIGHT - 1);
    caddr = (u32)((iz)cy * RASTER_WIDTH + cx);
    texel = tex.vram[caddr];
  } else {
    s32 ty = (tex.page_y + v) & (RASTER_HEIGHT - 1);
    s32 tx = (tex.page_x + u) & (RASTER_WIDTH - 1);
    taddr = (u32)((iz)ty * RASTER_WIDTH + tx);
    texel = tex.vram[taddr];
  }
  *read_tex_addr = taddr;
  *read_clut_addr = caddr;
  return texel;
}

static inline bool page_x_overlaps(s32 left, s32 count, s32 page_x,
                                   s32 width) {
  s32 const dst_end = left + count;
  s32 const page_end = page_x + width;
  if (page_end <= RASTER_WIDTH) {
    return left < page_end && page_x < dst_end;
  }
  // A page near the right edge wraps to x = 0 in the 1024-column VRAM row.
  return left < RASTER_WIDTH && page_x < dst_end
             ? true
             : left < (page_end - RASTER_WIDTH);
}

template <u32 Depth>
static inline bool span_feedback_possible(TextureInfo const& tex, s32 y, s32 x,
                                          s32 count) {
  constexpr s32 page_halfwords = Depth == 0 ? 64 : (Depth == 1 ? 128 : 256);
  bool const texture_row = y >= tex.page_y && y < tex.page_y + 256;
  if (texture_row &&
      page_x_overlaps(x, count, tex.page_x, page_halfwords)) {
    return true;
  }
  if constexpr (Depth == 1) {
    if (y == (tex.clut_y & (RASTER_HEIGHT - 1)) &&
        page_x_overlaps(x, count, tex.clut_x, 256)) {
      return true;
    }
  }
  return false;
}

template <u32 Depth>
static inline bool rect_feedback_possible(TextureInfo const& tex, s32 x_begin,
                                          s32 x_end, s32 y_begin,
                                          s32 y_end) {
  constexpr s32 page_halfwords = Depth == 0 ? 64 : (Depth == 1 ? 128 : 256);
  s32 const count = x_end - x_begin + 1;
  if (count <= 0 || y_begin > y_end) {
    return false;
  }
  bool const texture_rows = y_begin < tex.page_y + 256 && y_end >= tex.page_y;
  if (texture_rows &&
      page_x_overlaps(x_begin, count, tex.page_x, page_halfwords)) {
    return true;
  }
  if constexpr (Depth == 1) {
    s32 const clut_row = tex.clut_y & (RASTER_HEIGHT - 1);
    if (y_begin <= clut_row && y_end >= clut_row &&
        page_x_overlaps(x_begin, count, tex.clut_x, 256)) {
      return true;
    }
  }
  return false;
}

static inline u32 shade_channel5(u32 texel5, u32 color8) {
  u32 value = (expand5(texel5) * color8) >> 10;
  return value > 31 ? 31 : value;
}

static inline u16 shade_texel(u16 texel, u32 cr, u32 cg, u32 cb) {
  u32 r5 = shade_channel5(texel & 0x1F, cr);
  u32 g5 = shade_channel5((texel >> 5) & 0x1F, cg);
  u32 b5 = shade_channel5((texel >> 10) & 0x1F, cb);
  return (u16)(r5 | (g5 << 5) | (b5 << 10));
}

static void build_shade_lut(u32 cr, u32 cg, u32 cb, u8* lut) {
  for (u32 v = 0; v < 32; v++) {
    u32 expanded = expand5(v);
    u32 r = (expanded * cr) >> 7;
    u32 g = (expanded * cg) >> 7;
    u32 b = (expanded * cb) >> 7;
    lut[v] = (u8)(r > 255 ? 255 : r);
    lut[32 + v] = (u8)(g > 255 ? 255 : g);
    lut[64 + v] = (u8)(b > 255 ? 255 : b);
  }
}

// Builds the flat-texture palette for 4-bit or 8-bit pages. Every entry is the
// shaded output color with the texel alpha bit, or 0x10000 when the sampled
// CLUT color is zero and the pixel is transparent.
template <u32 Depth>
static void build_flat_palette(TextureInfo const& tex, bool raw, u32 cr, u32 cg,
                               u32 cb, u32* palette) {
  iz base = (iz)(tex.clut_y & (RASTER_HEIGHT - 1)) * RASTER_WIDTH;
  u32 const count = Depth == 0 ? 16u : 256u;
  for (u32 i = 0; i < count; i++) {
    u16 texel = tex.vram[base + ((((u32)tex.clut_x + i) & (RASTER_WIDTH - 1)))];
    if (texel == 0) {
      palette[i] = 0x10000u;
    } else if (raw) {
      palette[i] = (u32)texel;
    } else {
      u16 rgb = shade_texel(texel, cr, cg, cb);
      palette[i] = (u32)(rgb | (texel & 0x8000u));
    }
  }
}

template <u32 Depth, bool Window>
static inline u16 sample_texel_depth(TextureInfo const& tex, s32 u, s32 v) {
  u &= 0xFF;
  v &= 0xFF;
  if constexpr (Window) {
    u = (s32)(((u32)u & tex.mask_u) | tex.or_u);
    v = (s32)(((u32)v & tex.mask_v) | tex.or_v);
  }

  if constexpr (Depth == 0) {
    s32 ty = (tex.page_y + v) & (RASTER_HEIGHT - 1);
    u8 const* row = (u8 const*)(tex.vram + (iz)ty * RASTER_WIDTH);
    s32 byte_off = (2 * tex.page_x + (u >> 1)) & (2 * RASTER_WIDTH - 1);
    u8 byte = row[byte_off];
    u32 index = (u & 1) ? (u32)(byte >> 4) : (u32)(byte & 0xF);
    s32 cx = (tex.clut_x + (s32)index) & (RASTER_WIDTH - 1);
    s32 cy = tex.clut_y & (RASTER_HEIGHT - 1);
    return tex.vram[(iz)cy * RASTER_WIDTH + cx];
  } else if constexpr (Depth == 1) {
    s32 ty = (tex.page_y + v) & (RASTER_HEIGHT - 1);
    u8 const* row = (u8 const*)(tex.vram + (iz)ty * RASTER_WIDTH);
    s32 byte_off = (2 * tex.page_x + u) & (2 * RASTER_WIDTH - 1);
    u32 index = row[byte_off];
    s32 cx = (tex.clut_x + (s32)index) & (RASTER_WIDTH - 1);
    s32 cy = tex.clut_y & (RASTER_HEIGHT - 1);
    return tex.vram[(iz)cy * RASTER_WIDTH + cx];
  } else {
    s32 ty = (tex.page_y + v) & (RASTER_HEIGHT - 1);
    s32 tx = (tex.page_x + u) & (RASTER_WIDTH - 1);
    return tex.vram[(iz)ty * RASTER_WIDTH + tx];
  }
}

static bool edge_within_limits(RasterVertexEx const& a,
                               RasterVertexEx const& b) {
  s32 dx = b.x - a.x;
  s32 dy = b.y - a.y;
  if (dx < 0) {
    dx = -dx;
  }
  if (dy < 0) {
    dy = -dy;
  }
  return dx <= 1023 && dy <= 511;
}

static bool triangle_edges_ok(RasterVertexEx const* v) {
  return edge_within_limits(v[0], v[1]) && edge_within_limits(v[1], v[2]) &&
         edge_within_limits(v[2], v[0]);
}

static bool quad_edges_ok(RasterVertexEx const* v) {
  // Perimeter edges plus the 2-3 diagonal; 1-4 is not compared.
  // ps1_docs/gpu/rendering-attributes.md
  return edge_within_limits(v[0], v[1]) && edge_within_limits(v[1], v[3]) &&
         edge_within_limits(v[3], v[2]) && edge_within_limits(v[2], v[0]) &&
         edge_within_limits(v[1], v[2]);
}

// Polygon coverage tests each pixel against the three directed edges with the
// hardware top-left rule. A pixel exactly on an edge belongs to the polygon
// only when that edge is a top or left edge, so two polygons that share an edge
// cover each pixel exactly once. Testing the pixel position also absorbs the
// one-pixel gaps a mesh leaves between primitives whose shared vertices do not
// coincide, which otherwise show the cleared frame buffer.
// ps1_docs/gpu/render-polygon-commands.md
static inline s32 edge_function(RasterVertexEx const& a,
                                RasterVertexEx const& b, s32 x, s32 y) {
  return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
}

static s32 gradient_x(s32 a0, s32 a1, s32 a2, RasterVertexEx const* v,
                      ExactDiv const& div) {
  s64 num =
      (s64)(a0 - a2) * (v[1].y - v[2].y) - (s64)(a1 - a2) * (v[0].y - v[2].y);
  return (s32)exact_div_trunc(div, num * 256);
}

static s32 gradient_y(s32 a0, s32 a1, s32 a2, RasterVertexEx const* v,
                      ExactDiv const& div) {
  s64 num =
      (s64)(a1 - a2) * (v[0].x - v[2].x) - (s64)(a0 - a2) * (v[1].x - v[2].x);
  return (s32)exact_div_trunc(div, num * 256);
}

// 16.16 texture-coordinate gradient per pixel. Narrowing to 16.16 before the
// division keeps the per-pixel truncation below 1/65536 texel, so the sampled
// texel cannot drift across a long span.
// ps1_docs/gpu/render-polygon-commands.md
static s64 plane_numerator_x(s32 a0, s32 a1, s32 a2, RasterVertexEx const* v) {
  return (s64)(a0 - a2) * (v[1].y - v[2].y) -
         (s64)(a1 - a2) * (v[0].y - v[2].y);
}

static s64 plane_numerator_y(s32 a0, s32 a1, s32 a2, RasterVertexEx const* v) {
  return (s64)(a1 - a2) * (v[0].x - v[2].x) -
         (s64)(a0 - a2) * (v[1].x - v[2].x);
}

static s64 texture_gradient(s64 num, ExactDiv const& div) {
  return exact_div_trunc(div, num * 65536);
}

// Exact 16.16 value of the plane at (x, y), without the gradient truncation.
static s64 plane_value_exact(s32 base, s64 num_x, s64 num_y, ExactDiv const& div,
                             s32 x, s32 y, s32 ax, s32 ay) {
  s64 whole = (s64)base * div.denom + num_x * (s64)(x - ax) +
              num_y * (s64)(y - ay);
  return exact_div_trunc(div, whole * 65536);
}

template <bool Textured, bool Gouraud>
static bool setup_triangle(RasterState const* state, RasterPrim const* prim,
                           iz i0, iz i1, iz i2, Triangle* tri) {
  RasterVertex const* src[3] = {&prim->verts[i0], &prim->verts[i1],
                                &prim->verts[i2]};
  for (iz i = 0; i < 3; i++) {
    tri->verts[i].x = src[i]->x + state->offset_x;
    tri->verts[i].y = src[i]->y + state->offset_y;
    tri->verts[i].u = src[i]->u;
    tri->verts[i].v = src[i]->v;
    tri->verts[i].r = src[i]->r;
    tri->verts[i].g = src[i]->g;
    tri->verts[i].b = src[i]->b;
  }

  RasterVertexEx const* v = tri->verts;
  tri->denom = (v[0].x - v[2].x) * (v[1].y - v[2].y) -
               (v[1].x - v[2].x) * (v[0].y - v[2].y);
  if (tri->denom == 0) {
    return false;
  }
  ExactDiv const div = make_exact_div(tri->denom);

  // Color gradients are only consumed by Gouraud triangles and texture
  // gradients only by textured ones; the policy is fixed per primitive, so
  // skip the divisions the primitive will never read.
  if constexpr (Gouraud) {
    tri->gr_dx = gradient_x(v[0].r, v[1].r, v[2].r, v, div);
    tri->gg_dx = gradient_x(v[0].g, v[1].g, v[2].g, v, div);
    tri->gb_dx = gradient_x(v[0].b, v[1].b, v[2].b, v, div);
    tri->gr_dy = gradient_y(v[0].r, v[1].r, v[2].r, v, div);
    tri->gg_dy = gradient_y(v[0].g, v[1].g, v[2].g, v, div);
    tri->gb_dy = gradient_y(v[0].b, v[1].b, v[2].b, v, div);
  }

  if constexpr (Textured) {
    tri->x_min = min_s32(v[0].x, min_s32(v[1].x, v[2].x));
    tri->y_min = min_s32(v[0].y, min_s32(v[1].y, v[2].y));
    s64 u_nx = plane_numerator_x(v[0].u, v[1].u, v[2].u, v);
    s64 u_ny = plane_numerator_y(v[0].u, v[1].u, v[2].u, v);
    s64 v_nx = plane_numerator_x(v[0].v, v[1].v, v[2].v, v);
    s64 v_ny = plane_numerator_y(v[0].v, v[1].v, v[2].v, v);
    tri->gu_dx = texture_gradient(u_nx, div);
    tri->gu_dy = texture_gradient(u_ny, div);
    tri->gv_dx = texture_gradient(v_nx, div);
    tri->gv_dy = texture_gradient(v_ny, div);
    tri->gu_origin = plane_value_exact(v[0].u, u_nx, u_ny, div, tri->x_min,
                                       tri->y_min, v[0].x, v[0].y);
    tri->gv_origin = plane_value_exact(v[0].v, v_nx, v_ny, div, tri->x_min,
                                       tri->y_min, v[0].x, v[0].y);
  }
  return true;
}

// 8.8 attribute value at a pixel centre.
static s32 plane_value(s32 base, s32 gx, s32 gy, s32 x, s32 y, s32 ax, s32 ay) {
  s32 dx = 2 * x + 1 - 2 * ax;
  s32 dy = 2 * y + 1 - 2 * ay;
  s64 delta = (s64)gx * dx + (s64)gy * dy;
  return base * 256 + (s32)(delta >> 1);
}

// 16.16 texture coordinate at the span's first pixel. Textured polygons are
// sampled at the pixel's integer position, not its centre: a reference image
// for PeterLemon's RenderTexturePolygon15BPP
// (roms/tests/PeterLemon-PSX/GPU/16BPP/RenderTexturePolygon/15BPP) maps a
// 48-pixel-tall triangle to 64 texture rows and draws texel row 62 at y = 79,
// while the centre evaluation lands on row 63 and drops the 16 pixels the
// reference draws. ps1_docs/ does not state where the hardware samples a
// polygon texcoord; the reference image pins it. Stepping from the exact value
// at the triangle's top-left corner reproduces the hardware span walker, which
// grows the gradient-truncation error from the top scanline and the left edge.
// ps1_docs/gpu/render-polygon-commands.md
// ps1_docs/gpu/rendering-attributes.md
static s64 span_texture_start(s64 origin, s64 gx, s64 gy, s32 x, s32 y,
                              s32 x_min, s32 y_min) {
  return origin + gx * (s64)(x - x_min) + gy * (s64)(y - y_min);
}

static u16 blend_semi(u16 back, u16 front, u32 mode) {
  u32 br = back & 0x1F;
  u32 bg = (back >> 5) & 0x1F;
  u32 bb = (back >> 10) & 0x1F;
  u32 fr = front & 0x1F;
  u32 fg = (front >> 5) & 0x1F;
  u32 fb = (front >> 10) & 0x1F;

  u32 r = 0;
  u32 g = 0;
  u32 b = 0;
  switch (mode) {
  case 0:
    r = (br + fr) >> 1;
    g = (bg + fg) >> 1;
    b = (bb + fb) >> 1;
    break;
  case 1:
    r = (u32)min_s32((s32)(br + fr), 31);
    g = (u32)min_s32((s32)(bg + fg), 31);
    b = (u32)min_s32((s32)(bb + fb), 31);
    break;
  case 2:
    r = br > fr ? br - fr : 0;
    g = bg > fg ? bg - fg : 0;
    b = bb > fb ? bb - fb : 0;
    break;
  default:
    r = (u32)min_s32((s32)(br + (fr >> 2)), 31);
    g = (u32)min_s32((s32)(bg + (fg >> 2)), 31);
    b = (u32)min_s32((s32)(bb + (fb >> 2)), 31);
    break;
  }
  return (u16)(r | (g << 5) | (b << 10));
}

static inline void write_palette_semi_pixel(u16* dst, u32 entry, bool semi_flag,
                                            u32 semi_mode, bool mask_check,
                                            bool mask_set) {
  if ((entry & 0x10000u) != 0) {
    return;
  }
  bool apply_semi = semi_flag && (entry & 0x8000u) != 0;
  u16 front = (u16)(entry & 0x7FFFu);
  u16 back = dst[0];
  u16 out = apply_semi ? blend_semi(back, front, semi_mode) : front;
  if (mask_check) {
    out = (back & 0x8000) ? back : out;
  }
  if (mask_set) {
    out |= 0x8000;
  } else {
    out |= (u16)(entry & 0x8000u);
  }
  dst[0] = out;
}

#if defined(_M_X64) || defined(__SSE2__)
template <int Mode>
static inline __m128i blend_semi_vec(__m128i back, __m128i front) {
  __m128i const m1f = _mm_set1_epi16(0x1F);
  __m128i const zero = _mm_setzero_si128();
  __m128i br = _mm_and_si128(back, m1f);
  __m128i bg = _mm_and_si128(_mm_srli_epi16(back, 5), m1f);
  __m128i bb = _mm_and_si128(_mm_srli_epi16(back, 10), m1f);
  __m128i fr = _mm_and_si128(front, m1f);
  __m128i fg = _mm_and_si128(_mm_srli_epi16(front, 5), m1f);
  __m128i fb = _mm_and_si128(_mm_srli_epi16(front, 10), m1f);
  __m128i r;
  __m128i g;
  __m128i b;
  if constexpr (Mode == 0) {
    r = _mm_srli_epi16(_mm_add_epi16(br, fr), 1);
    g = _mm_srli_epi16(_mm_add_epi16(bg, fg), 1);
    b = _mm_srli_epi16(_mm_add_epi16(bb, fb), 1);
  } else if constexpr (Mode == 1) {
    r = _mm_min_epi16(_mm_add_epi16(br, fr), m1f);
    g = _mm_min_epi16(_mm_add_epi16(bg, fg), m1f);
    b = _mm_min_epi16(_mm_add_epi16(bb, fb), m1f);
  } else if constexpr (Mode == 2) {
    r = _mm_max_epi16(_mm_sub_epi16(br, fr), zero);
    g = _mm_max_epi16(_mm_sub_epi16(bg, fg), zero);
    b = _mm_max_epi16(_mm_sub_epi16(bb, fb), zero);
  } else {
    r = _mm_min_epi16(_mm_add_epi16(br, _mm_srli_epi16(fr, 2)), m1f);
    g = _mm_min_epi16(_mm_add_epi16(bg, _mm_srli_epi16(fg, 2)), m1f);
    b = _mm_min_epi16(_mm_add_epi16(bb, _mm_srli_epi16(fb, 2)), m1f);
  }
  return _mm_or_si128(
      r, _mm_or_si128(_mm_slli_epi16(g, 5), _mm_slli_epi16(b, 10)));
}

static inline __m128i blend_semi_vec_mode(__m128i back, __m128i front,
                                          u32 mode) {
  switch (mode & 3u) {
  case 0:
    return blend_semi_vec<0>(back, front);
  case 1:
    return blend_semi_vec<1>(back, front);
  case 2:
    return blend_semi_vec<2>(back, front);
  default:
    return blend_semi_vec<3>(back, front);
  }
}

static inline __m128i clamp_color8_vec(__m128i lo, __m128i hi) {
  __m128i v = _mm_packs_epi32(_mm_srai_epi32(lo, 8), _mm_srai_epi32(hi, 8));
  v = _mm_max_epi16(v, _mm_setzero_si128());
  return _mm_min_epi16(v, _mm_set1_epi16(255));
}

static inline __m128i expand5_vec(__m128i v) {
  return _mm_or_si128(_mm_slli_epi16(v, 3), _mm_srli_epi16(v, 2));
}

static inline __m128i make_dither_vec(s32 x, s32 y) {
  s16 offsets[8];
  for (s32 k = 0; k < 8; k++) {
    offsets[k] = DITHER[(y & 3) * 4 + ((x + k) & 3)];
  }
  return _mm_loadu_si128((__m128i const*)offsets);
}

template <bool Dither>
static inline __m128i clamp_color5_vec(__m128i lo, __m128i hi, __m128i dither) {
  __m128i v = _mm_packs_epi32(_mm_srai_epi32(lo, 8), _mm_srai_epi32(hi, 8));
  v = _mm_max_epi16(v, _mm_setzero_si128());
  v = _mm_min_epi16(v, _mm_set1_epi16(255));
  if constexpr (Dither) {
    v = _mm_add_epi16(v, dither);
    v = _mm_max_epi16(v, _mm_setzero_si128());
    v = _mm_min_epi16(v, _mm_set1_epi16(255));
  }
  return _mm_srli_epi16(v, 3);
}

template <bool Dither>
static void fill_span_gouraud_solid_sse2(u16* dst, s32 count, s32 r, s32 g,
                                         s32 b, s32 dr, s32 dg, s32 db, s32 x,
                                         s32 y) {
  s32 i = 0;
  if (count >= 8) {
    __m128i rlo = _mm_set_epi32(r + 3 * dr, r + 2 * dr, r + dr, r);
    __m128i rhi = _mm_set_epi32(r + 7 * dr, r + 6 * dr, r + 5 * dr, r + 4 * dr);
    __m128i glo = _mm_set_epi32(g + 3 * dg, g + 2 * dg, g + dg, g);
    __m128i ghi = _mm_set_epi32(g + 7 * dg, g + 6 * dg, g + 5 * dg, g + 4 * dg);
    __m128i blo = _mm_set_epi32(b + 3 * db, b + 2 * db, b + db, b);
    __m128i bhi = _mm_set_epi32(b + 7 * db, b + 6 * db, b + 5 * db, b + 4 * db);
    __m128i dr8 = _mm_set1_epi32(8 * dr);
    __m128i dg8 = _mm_set1_epi32(8 * dg);
    __m128i db8 = _mm_set1_epi32(8 * db);
    __m128i dither = Dither ? make_dither_vec(x, y) : _mm_setzero_si128();
    for (; i + 7 < count; i += 8) {
      __m128i r5 = clamp_color5_vec<Dither>(rlo, rhi, dither);
      __m128i g5 = clamp_color5_vec<Dither>(glo, ghi, dither);
      __m128i b5 = clamp_color5_vec<Dither>(blo, bhi, dither);
      __m128i pix = _mm_or_si128(
          r5, _mm_or_si128(_mm_slli_epi16(g5, 5), _mm_slli_epi16(b5, 10)));
      _mm_storeu_si128((__m128i*)(dst + i), pix);
      rlo = _mm_add_epi32(rlo, dr8);
      rhi = _mm_add_epi32(rhi, dr8);
      glo = _mm_add_epi32(glo, dg8);
      ghi = _mm_add_epi32(ghi, dg8);
      blo = _mm_add_epi32(blo, db8);
      bhi = _mm_add_epi32(bhi, db8);
      r += 8 * dr;
      g += 8 * dg;
      b += 8 * db;
    }
  }
  for (; i < count; i++) {
    u32 cr = clamp_u8(r >> 8);
    u32 cg = clamp_u8(g >> 8);
    u32 cb = clamp_u8(b >> 8);
    if constexpr (Dither) {
      iz d = (iz)((y & 3) * 4 + ((x + (u32)i) & 3));
      cr = clamp_u8((s32)cr + DITHER[d]);
      cg = clamp_u8((s32)cg + DITHER[d]);
      cb = clamp_u8((s32)cb + DITHER[d]);
    }
    u16 color = (u16)((cr >> 3) | ((cg >> 3) << 5) | ((cb >> 3) << 10));
    dst[i] = color;
    r += dr;
    g += dg;
    b += db;
  }
}

template <int Mode, bool Dither>
static void fill_span_gouraud_semi_sse2(u16* dst, s32 count, s32 r, s32 g,
                                        s32 b, s32 dr, s32 dg, s32 db, s32 x,
                                        s32 y) {
  s32 i = 0;
  if (count >= 8) {
    __m128i rlo = _mm_set_epi32(r + 3 * dr, r + 2 * dr, r + dr, r);
    __m128i rhi = _mm_set_epi32(r + 7 * dr, r + 6 * dr, r + 5 * dr, r + 4 * dr);
    __m128i glo = _mm_set_epi32(g + 3 * dg, g + 2 * dg, g + dg, g);
    __m128i ghi = _mm_set_epi32(g + 7 * dg, g + 6 * dg, g + 5 * dg, g + 4 * dg);
    __m128i blo = _mm_set_epi32(b + 3 * db, b + 2 * db, b + db, b);
    __m128i bhi = _mm_set_epi32(b + 7 * db, b + 6 * db, b + 5 * db, b + 4 * db);
    __m128i dr8 = _mm_set1_epi32(8 * dr);
    __m128i dg8 = _mm_set1_epi32(8 * dg);
    __m128i db8 = _mm_set1_epi32(8 * db);
    __m128i dither = Dither ? make_dither_vec(x, y) : _mm_setzero_si128();
    for (; i + 7 < count; i += 8) {
      __m128i r5 = clamp_color5_vec<Dither>(rlo, rhi, dither);
      __m128i g5 = clamp_color5_vec<Dither>(glo, ghi, dither);
      __m128i b5 = clamp_color5_vec<Dither>(blo, bhi, dither);
      __m128i front = _mm_or_si128(
          r5, _mm_or_si128(_mm_slli_epi16(g5, 5), _mm_slli_epi16(b5, 10)));
      __m128i back = _mm_loadu_si128((__m128i const*)(dst + i));
      _mm_storeu_si128((__m128i*)(dst + i), blend_semi_vec<Mode>(back, front));
      rlo = _mm_add_epi32(rlo, dr8);
      rhi = _mm_add_epi32(rhi, dr8);
      glo = _mm_add_epi32(glo, dg8);
      ghi = _mm_add_epi32(ghi, dg8);
      blo = _mm_add_epi32(blo, db8);
      bhi = _mm_add_epi32(bhi, db8);
      r += 8 * dr;
      g += 8 * dg;
      b += 8 * db;
    }
  }
  for (; i < count; i++) {
    u32 cr = clamp_u8(r >> 8);
    u32 cg = clamp_u8(g >> 8);
    u32 cb = clamp_u8(b >> 8);
    if constexpr (Dither) {
      iz d = (iz)((y & 3) * 4 + ((x + (u32)i) & 3));
      cr = clamp_u8((s32)cr + DITHER[d]);
      cg = clamp_u8((s32)cg + DITHER[d]);
      cb = clamp_u8((s32)cb + DITHER[d]);
    }
    u16 front = (u16)((cr >> 3) | ((cg >> 3) << 5) | ((cb >> 3) << 10));
    dst[i] = blend_semi(dst[i], front, (u32)Mode);
    r += dr;
    g += dg;
    b += db;
  }
}

template <int Mode>
static void fill_span_solid_semi_sse2(u16* dst, s32 count, u16 color) {
  s32 i = 0;
  if (count >= 8) {
    __m128i front = _mm_set1_epi16((short)color);
    for (; i + 7 < count; i += 8) {
      __m128i back = _mm_loadu_si128((__m128i const*)(dst + i));
      _mm_storeu_si128((__m128i*)(dst + i), blend_semi_vec<Mode>(back, front));
    }
  }
  for (; i < count; i++) {
    dst[i] = blend_semi(dst[i], color, (u32)Mode);
  }
}
#endif

static SLOP_FORCEINLINE void fill_span_solid(u16* dst, s32 count, u16 color) {
  s32 i = 0;
#if defined(_M_X64) || defined(__SSE2__)
  __m128i fill = _mm_set1_epi16((short)color);
  for (; i + 31 < count; i += 32) {
    _mm_storeu_si128((__m128i*)(dst + i), fill);
    _mm_storeu_si128((__m128i*)(dst + i + 8), fill);
    _mm_storeu_si128((__m128i*)(dst + i + 16), fill);
    _mm_storeu_si128((__m128i*)(dst + i + 24), fill);
  }
  for (; i + 7 < count; i += 8) {
    _mm_storeu_si128((__m128i*)(dst + i), fill);
  }
#endif
  u32 pair = (u32)color | ((u32)color << 16);
  u64 quad = (u64)pair | ((u64)pair << 32);
  for (; i + 3 < count; i += 4) {
    mem_copy(dst + i, &quad, (iz)sizeof(quad));
  }
  for (; i + 1 < count; i += 2) {
    mem_copy(dst + i, &pair, (iz)sizeof(pair));
  }
  if (i < count) {
    dst[i] = color;
  }
}

template <int FlatMode, int DitherMode, int SemiMode>
static void write_span_untextured_t(SpanParams const& p) {
  // Mode parameters follow write_span_textured_t: -1 keeps the runtime
  // flag, 0 forces it off, 1 forces it on. SemiMode 1-4 selects the blend
  // mode directly (SemiMode-1) so the per-pixel blend switch compiles away.
  bool flat = FlatMode >= 0 ? (FlatMode != 0) : p.flat;
  bool dither = DitherMode >= 0 ? (DitherMode != 0) : p.dither;
  bool semi = SemiMode >= 0 ? (SemiMode != 0) : p.semi;
  // Load the span fields once into locals; the destination stores otherwise
  // force the compiler to reload them through `p` on every pixel.
  u16* dst = p.dst;
  s32 count = p.count;
  s32 dr = p.dr;
  s32 dg = p.dg;
  s32 db = p.db;
  s32 x = p.x;
  s32 y = p.y;
  u16* tag_dst = p.tag_dst;
  u16 tag = p.tag;
  bool mask_check = p.mask_check;
  bool mask_set = p.mask_set;
  u32 semi_mode = p.semi_mode;
#if defined(_M_X64) || defined(__SSE2__)
  if (!p.scalar_reference && !mask_check && !mask_set && !tag_dst) {
    if constexpr (SemiMode == 0) {
      if constexpr (FlatMode == 1) {
        if (!dither) {
          u16 color = (u16)(((u32)p.r >> 3) | (((u32)p.g >> 3) << 5) |
                            (((u32)p.b >> 3) << 10));
          fill_span_solid(dst, count, color);
          return;
        }
      } else if constexpr (FlatMode == 0) {
        if constexpr (DitherMode == 1) {
          fill_span_gouraud_solid_sse2<true>(dst, count, p.r, p.g, p.b, dr, dg,
                                             db, x, y);
          return;
        } else if constexpr (DitherMode == 0) {
          if (!dither) {
            fill_span_gouraud_solid_sse2<false>(dst, count, p.r, p.g, p.b, dr,
                                                dg, db, x, y);
            return;
          }
        }
      }
    } else if constexpr (SemiMode > 0) {
      if constexpr (FlatMode == 1) {
        if (!dither) {
          u16 color = (u16)(((u32)p.r >> 3) | (((u32)p.g >> 3) << 5) |
                            (((u32)p.b >> 3) << 10));
          fill_span_solid_semi_sse2<SemiMode - 1>(dst, count, color);
          return;
        }
      } else if constexpr (FlatMode == 0) {
        if constexpr (DitherMode == 1) {
          fill_span_gouraud_semi_sse2<SemiMode - 1, true>(
              dst, count, p.r, p.g, p.b, dr, dg, db, x, y);
          return;
        } else if constexpr (DitherMode == 0) {
          if (!dither) {
            fill_span_gouraud_semi_sse2<SemiMode - 1, false>(
                dst, count, p.r, p.g, p.b, dr, dg, db, x, y);
            return;
          }
        }
      }
    }
  }
#endif
  // The common case carries no dither, blend, mask, or tag. Split it out so
  // the inner loop is a plain store walk instead of four per-pixel branches.
  if (!dither && !semi && !mask_check && !mask_set && !tag_dst) {
    if (flat) {
      u16 color = (u16)(((u32)p.r >> 3) | (((u32)p.g >> 3) << 5) |
                        (((u32)p.b >> 3) << 10));
      fill_span_solid(dst, count, color);
      return;
    }
    s32 r = p.r;
    s32 g = p.g;
    s32 b = p.b;
    for (s32 i = 0; i < count; i++) {
      u16 color =
          (u16)((clamp_u8(r >> 8) >> 3) | ((clamp_u8(g >> 8) >> 3) << 5) |
                ((clamp_u8(b >> 8) >> 3) << 10));
      dst[i] = color;
      r += dr;
      g += dg;
      b += db;
    }
    return;
  }

  s32 r = p.r;
  s32 g = p.g;
  s32 b = p.b;
  for (s32 i = 0; i < count; i++) {
    u32 cr = flat ? (u32)r : clamp_u8(r >> 8);
    u32 cg = flat ? (u32)g : clamp_u8(g >> 8);
    u32 cb = flat ? (u32)b : clamp_u8(b >> 8);

    if (dither) {
      iz d = (iz)((y & 3) * 4 + ((x + (u32)i) & 3));
      cr = clamp_u8((s32)cr + DITHER[d]);
      cg = clamp_u8((s32)cg + DITHER[d]);
      cb = clamp_u8((s32)cb + DITHER[d]);
    }

    u16 front = (u16)((cr >> 3) | ((cg >> 3) << 5) | ((cb >> 3) << 10));
    u16 back = dst[i];
    u16 out;
    if constexpr (SemiMode > 0) {
      out = blend_semi(back, front, (u32)(SemiMode - 1));
    } else if constexpr (SemiMode == 0) {
      out = front;
    } else {
      out = semi ? blend_semi(back, front, semi_mode) : front;
    }
    if (mask_check) {
      out = (back & 0x8000) ? back : out;
    }
    if (mask_set) {
      out |= 0x8000;
    }
    dst[i] = out;
    if (tag_dst) {
      tag_dst[i] = tag;
    }

    r += dr;
    g += dg;
    b += db;
  }
}

static SpanWriter select_span_untextured_writer(SpanParams const& p) {
  if (!p.mask_check && !p.mask_set && !p.tag_dst) {
    int semi = p.semi ? (int)(p.semi_mode & 3u) + 1 : 0;
#define SELECT_UNTEXTURED(FlatMode, DitherMode)                                \
  switch (semi) {                                                              \
  case 0:                                                                      \
    return &write_span_untextured_t<FlatMode, DitherMode, 0>;                  \
  case 1:                                                                      \
    return &write_span_untextured_t<FlatMode, DitherMode, 1>;                  \
  case 2:                                                                      \
    return &write_span_untextured_t<FlatMode, DitherMode, 2>;                  \
  case 3:                                                                      \
    return &write_span_untextured_t<FlatMode, DitherMode, 3>;                  \
  default:                                                                     \
    return &write_span_untextured_t<FlatMode, DitherMode, 4>;                  \
  }
    if (p.flat && p.dither) {
      SELECT_UNTEXTURED(1, 1)
    } else if (p.flat) {
      SELECT_UNTEXTURED(1, 0)
    } else if (p.dither) {
      SELECT_UNTEXTURED(0, 1)
    } else {
      SELECT_UNTEXTURED(0, 0)
    }
#undef SELECT_UNTEXTURED
  }
  return &write_span_untextured_t<-1, -1, -1>;
}

static void write_span_untextured(SpanParams const& p) {
  select_span_untextured_writer(p)(p);
}

template <u32 Depth, bool Plain, bool Flat, bool Window, int RawMode = -1,
          int SemiMode = -1, int DitherMode = -1, int MaskMode = -1,
          int TagMode = -1, int VectorMode = -1>
static void write_span_textured_t(SpanParams const& p) {
  // Load span fields into locals before the loop. Destination stores through
  // a pointer potentially read from `p` otherwise keep the compiler reloading
  // gradients and texture setup from memory on every pixel.
  u16* dst = p.dst;
  s32 count = p.count;
  s32 x = p.x;
  s32 y = p.y;
  TextureInfo tex = p.tex;
  u16* tag_dst = p.tag_dst;
  u16 tag = p.tag;
  u32 semi_mode = p.semi_mode;
  s64 du = p.du;
  s64 dv = p.dv;
  s32 dr = p.dr;
  s32 dg = p.dg;
  s32 db = p.db;
  u32 const* palette = p.flat_palette;
  constexpr bool RAW_RUNTIME = RawMode < 0;
  constexpr bool SEMI_RUNTIME = SemiMode < 0;
  constexpr bool DITHER_RUNTIME = DitherMode < 0;
  constexpr bool MASK_RUNTIME = MaskMode < 0;
  constexpr bool TAG_RUNTIME = TagMode < 0;
  bool raw_flag = RAW_RUNTIME ? p.raw : (RawMode != 0);
  bool semi_flag = SEMI_RUNTIME ? p.semi : (SemiMode != 0);
  bool dither_flag = DITHER_RUNTIME ? p.dither : (DitherMode != 0);
  bool mask_check = MASK_RUNTIME ? p.mask_check : (MaskMode & 1) != 0;
  bool mask_set = MASK_RUNTIME ? p.mask_set : (MaskMode & 2) != 0;
  bool tag_on = TAG_RUNTIME ? (tag_dst != nullptr) : (TagMode != 0);

  if constexpr (Flat && (Depth == 0 || Depth == 1)) {
    if (palette != nullptr) {
      s32 start_i = 0;
#if defined(_M_X64) || defined(__SSE2__)
      if (!p.scalar_reference && Plain && !Window && du == (s64)1 << 16 &&
          dv == 0 && (p.u & 0xFFFF) == 0 && (p.v & 0xFFFF) == 0) {
        s32 uu0 = (s32)(p.u >> 16) & 0xFF;
        s32 vv = (s32)(p.v >> 16) & 0xFF;
        bool const no_wrap =
            Depth == 0
                ? (2 * tex.page_x + ((uu0 + count - 1) >> 1) < 2 * RASTER_WIDTH)
                : (2 * tex.page_x + uu0 + count <= 2 * RASTER_WIDTH);
        if (uu0 + count <= 256 && no_wrap) {
          s32 ty = (tex.page_y + vv) & (RASTER_HEIGHT - 1);
          u16 const* row = tex.vram + (iz)ty * RASTER_WIDTH;
          s32 i = 0;
          if constexpr (Depth == 0) {
            u8 const* bytes = (u8 const*)row + 2 * tex.page_x + (uu0 >> 1);
            if ((uu0 & 1) != 0 && count > 0) {
              u32 entry = palette[(*bytes++) >> 4];
              dst[0] = (entry & 0x10000u) ? dst[0] : (u16)entry;
              i = 1;
            }
            for (; i + 1 < count; i += 2) {
              u8 byte = *bytes++;
              u32 e0 = palette[byte & 0xFu];
              u32 e1 = palette[byte >> 4];
              dst[i] = (e0 & 0x10000u) ? dst[i] : (u16)e0;
              dst[i + 1] = (e1 & 0x10000u) ? dst[i + 1] : (u16)e1;
            }
            if (i < count) {
              u32 entry = palette[(*bytes) & 0xFu];
              dst[i] = (entry & 0x10000u) ? dst[i] : (u16)entry;
            }
          } else {
            u8 const* bytes = (u8 const*)row + 2 * tex.page_x + uu0;
            for (; i < count; i++) {
              u32 entry = palette[*bytes++];
              dst[i] = (entry & 0x10000u) ? dst[i] : (u16)entry;
            }
          }
          return;
        }
      }
      if (!p.scalar_reference && !Plain && semi_flag && !mask_check &&
          !mask_set && !tag_on && count >= 8 && Depth == 0) {
        u32 const stride = (u32)(dst - tex.vram);
        s64 pu = p.u;
        s64 pv = p.v;
        s32 i = 0;
        __m128i const alpha_mask = _mm_set1_epi16(-32768);
        for (; i + 7 < count; i += 8) {
          u32 entries[8];
          s64 const batch_u = pu;
          s64 const batch_v = pv;
          bool feedback = false;
          u32 const lo = stride + (u32)i;
          for (s32 k = 0; k < 8; k++) {
            u32 read_addr;
            u32 const index = sample_index_with_addr<Depth, Window>(
                tex, (s32)(pu >> 16), (s32)(pv >> 16), &read_addr);
            entries[k] = palette[index];
            feedback = feedback || ((read_addr - lo) < (u32)k);
            pu += du;
            pv += dv;
          }
          if (feedback) {
            pu = batch_u;
            pv = batch_v;
            for (s32 k = 0; k < 8; k++) {
              u32 index;
              if constexpr (Depth == 0) {
                index = sample_index_4bpp<Window>(tex, (s32)(pu >> 16),
                                                  (s32)(pv >> 16));
              } else {
                index = sample_index_8bpp<Window>(tex, (s32)(pu >> 16),
                                                  (s32)(pv >> 16));
              }
              write_palette_semi_pixel(dst + i + k, palette[index], semi_flag,
                                       semi_mode, false, false);
              pu += du;
              pv += dv;
            }
            continue;
          }
          u16 color[8];
          u16 active[8];
          u16 semi_lane[8];
          bool any = false;
          for (s32 k = 0; k < 8; k++) {
            u32 const entry = entries[k];
            bool const act = (entry & 0x10000u) == 0;
            active[k] = act ? (u16)0xFFFF : 0;
            color[k] = (u16)entry;
            semi_lane[k] =
                (act && (entry & 0x8000u) != 0) ? (u16)0xFFFF : 0;
            any = any || act;
          }
          if (any) {
            __m128i front = _mm_loadu_si128((__m128i const*)color);
            __m128i active_mask = _mm_loadu_si128((__m128i const*)active);
            __m128i semi_mask = _mm_loadu_si128((__m128i const*)semi_lane);
            __m128i back = _mm_loadu_si128((__m128i const*)(dst + i));
            __m128i blended = blend_semi_vec_mode(back, front, semi_mode);
            blended = _mm_or_si128(blended, _mm_and_si128(front, alpha_mask));
            __m128i out =
                _mm_or_si128(_mm_andnot_si128(semi_mask, front),
                             _mm_and_si128(semi_mask, blended));
            out = _mm_or_si128(_mm_andnot_si128(active_mask, back),
                               _mm_and_si128(active_mask, out));
            _mm_storeu_si128((__m128i*)(dst + i), out);
          }
        }
        start_i = i;
      }
#endif
      s64 su = p.u + (s64)start_i * du;
      s64 sv = p.v + (s64)start_i * dv;
      for (s32 i = start_i; i < count; i++) {
        u32 index;
        if constexpr (Depth == 0) {
          index =
              sample_index_4bpp<Window>(tex, (s32)(su >> 16), (s32)(sv >> 16));
        } else {
          index =
              sample_index_8bpp<Window>(tex, (s32)(su >> 16), (s32)(sv >> 16));
        }
        u32 entry = palette[index];
        if constexpr (Plain) {
          u16 out = (entry & 0x10000u) ? dst[i] : (u16)entry;
          dst[i] = out;
        } else {
          if ((entry & 0x10000u) == 0) {
            write_palette_semi_pixel(dst + i, entry, semi_flag, semi_mode,
                                     mask_check, mask_set);
            if (tag_on) {
              tag_dst[i] = tag;
            }
          }
        }
        su += du;
        sv += dv;
      }
      return;
    }
  }

  // A four-bit CLUT is 16 entries. Loading it once per span keeps the
  // dependent pixel lookup in L1 instead of walking VRAM for every texel.
  u16 clut[16];
  if constexpr (Depth == 0) {
    iz base = (iz)(tex.clut_y & (RASTER_HEIGHT - 1)) * RASTER_WIDTH;
    for (u32 i = 0; i < 16; i++) {
      clut[i] = tex.vram[base + ((((u32)tex.clut_x + i) & (RASTER_WIDTH - 1)))];
    }
  }

  u8 const* shade_lut = p.shade_lut;
  if constexpr (Flat) {
    bool neutral = p.r == 128 && p.g == 128 && p.b == 128;

    // Raw or neutral modulation with no dither leaves the sampled texel color
    // untouched; copy it directly instead of expanding and re-packing it.
    if (!dither_flag && (raw_flag || neutral)) {
      s32 start_i = 0;
#if defined(_M_X64) || defined(__SSE2__)
      if (!p.scalar_reference && !Plain && semi_flag && !mask_check &&
          !mask_set && !tag_on && count >= 8) {
        u32 const stride = (u32)(dst - tex.vram);
        s64 su = p.u;
        s64 sv = p.v;
        s32 i = 0;
        __m128i const zero = _mm_setzero_si128();
        __m128i const alpha_mask = _mm_set1_epi16(-32768);
        for (; i + 7 < count; i += 8) {
          u16 texbuf[8];
          s64 const batch_u = su;
          s64 const batch_v = sv;
          bool feedback = false;
          u32 const lo = stride + (u32)i;
          for (s32 k = 0; k < 8; k++) {
            u32 read_tex;
            u32 read_clut;
            texbuf[k] = sample_texel_with_addr<Depth, Window>(
                tex, clut, (s32)(su >> 16), (s32)(sv >> 16), &read_tex,
                &read_clut);
            if ((read_tex - lo) < (u32)k ||
                (Depth != 0 && (read_clut - lo) < (u32)k)) {
              feedback = true;
            }
            su += du;
            sv += dv;
          }
          if (feedback) {
            su = batch_u;
            sv = batch_v;
            for (s32 k = 0; k < 8; k++) {
              u16 texel;
              if constexpr (Depth == 0) {
                texel = sample_texel_4bpp_cached<Window>(
                    tex, clut, (s32)(su >> 16), (s32)(sv >> 16));
              } else {
                texel = sample_texel_depth<Depth, Window>(
                    tex, (s32)(su >> 16), (s32)(sv >> 16));
              }
              if constexpr (Plain) {
                dst[i + k] = texel != 0 ? texel : dst[i + k];
              } else if (texel != 0) {
                bool apply_semi = semi_flag && (texel & 0x8000) != 0;
                u16 front = (u16)(texel & 0x7FFFu);
                u16 back = dst[i + k];
                u16 out =
                    apply_semi ? blend_semi(back, front, semi_mode) : front;
                out |= texel & 0x8000;
                dst[i + k] = out;
              }
              su += du;
              sv += dv;
            }
            continue;
          }
          __m128i t = _mm_loadu_si128((__m128i const*)texbuf);
          __m128i active_mask = _mm_cmpeq_epi16(t, zero);
          active_mask = _mm_xor_si128(active_mask, _mm_set1_epi16(-1));
          bool const any =
              _mm_movemask_epi8(active_mask) != 0;
          if (any) {
            __m128i back = _mm_loadu_si128((__m128i const*)(dst + i));
            __m128i out_active = t;
            if constexpr (!Plain) {
              if (semi_flag) {
                __m128i alpha_bits = _mm_and_si128(t, alpha_mask);
                __m128i semi_lane =
                    _mm_cmpeq_epi16(alpha_bits, alpha_mask);
                semi_lane = _mm_and_si128(semi_lane, active_mask);
                __m128i blended = blend_semi_vec_mode(back, t, semi_mode);
                blended =
                    _mm_or_si128(blended, _mm_and_si128(t, alpha_mask));
                out_active = _mm_or_si128(_mm_andnot_si128(semi_lane, t),
                                          _mm_and_si128(semi_lane, blended));
              }
            }
            __m128i out = _mm_or_si128(_mm_andnot_si128(active_mask, back),
                                       _mm_and_si128(active_mask, out_active));
            _mm_storeu_si128((__m128i*)(dst + i), out);
          }
        }
        start_i = i;
      }
#endif
      s64 su = p.u + (s64)start_i * du;
      s64 sv = p.v + (s64)start_i * dv;
      for (s32 i = start_i; i < count; i++) {
        u16 texel;
        if constexpr (Depth == 0) {
          texel = sample_texel_4bpp_cached<Window>(tex, clut, (s32)(su >> 16),
                                                   (s32)(sv >> 16));
        } else {
          texel = sample_texel_depth<Depth, Window>(tex, (s32)(su >> 16),
                                                    (s32)(sv >> 16));
        }
        if constexpr (Plain) {
          dst[i] = texel != 0 ? texel : dst[i];
        } else if (texel != 0) {
          {
            bool apply_semi = semi_flag && (texel & 0x8000) != 0;
            u16 front = (u16)(texel & 0x7FFFu);
            u16 back = dst[i];
            u16 out = apply_semi ? blend_semi(back, front, semi_mode) : front;
            if (mask_check) {
              out = (back & 0x8000) ? back : out;
            }
            if (mask_set) {
              out |= 0x8000;
            } else {
              out |= texel & 0x8000;
            }
            dst[i] = out;
            if (tag_on) {
              tag_dst[i] = tag;
            }
          }
        }
        su += du;
        sv += dv;
      }
      return;
    }

    if (shade_lut != nullptr) {
      s64 su = p.u;
      s64 sv = p.v;
      for (s32 i = 0; i < count; i++) {
        u16 texel;
        if constexpr (Depth == 0) {
          texel = sample_texel_4bpp_cached<Window>(tex, clut, (s32)(su >> 16),
                                                   (s32)(sv >> 16));
        } else {
          texel = sample_texel_depth<Depth, Window>(tex, (s32)(su >> 16),
                                                    (s32)(sv >> 16));
        }
        if (texel != 0) {
          u32 tr8 = shade_lut[texel & 0x1F];
          u32 tg8 = shade_lut[32 + ((texel >> 5) & 0x1F)];
          u32 tb8 = shade_lut[64 + ((texel >> 10) & 0x1F)];
          if (dither_flag) {
            iz d = (iz)((y & 3) * 4 + ((x + (u32)i) & 3));
            tr8 = clamp_u8((s32)tr8 + DITHER[d]);
            tg8 = clamp_u8((s32)tg8 + DITHER[d]);
            tb8 = clamp_u8((s32)tb8 + DITHER[d]);
          }
          u16 front =
              (u16)((tr8 >> 3) | ((tg8 >> 3) << 5) | ((tb8 >> 3) << 10));
          if constexpr (Plain) {
            dst[i] = (u16)(front | (texel & 0x8000));
          } else {
            bool apply_semi = semi_flag && (texel & 0x8000) != 0;
            u16 back = dst[i];
            u16 out = apply_semi ? blend_semi(back, front, semi_mode) : front;
            if (mask_check) {
              out = (back & 0x8000) ? back : out;
            }
            if (mask_set) {
              out |= 0x8000;
            } else {
              out |= texel & 0x8000;
            }
            dst[i] = out;
            if (tag_on) {
              tag_dst[i] = tag;
            }
          }
        }
        su += du;
        sv += dv;
      }
      return;
    }
  }

#if defined(_M_X64) || defined(__SSE2__)
  bool const vector_allowed =
      VectorMode >= 0 ? (VectorMode != 0)
                      : (Depth == 2 ? true : p.gouraud_vector_ok);
  if (!p.scalar_reference && Plain && !Flat && vector_allowed) {
    // Vectorize the per-pixel modulation for Gouraud textured spans: sample
    // eight texels in order, then shade all eight with SSE2. The texel sample
    // order (and therefore any VRAM feedback) matches the scalar walker.
    s32 i = 0;
    s32 rr = p.r;
    s32 gg = p.g;
    s32 bb = p.b;
    s64 u = p.u;
    s64 v = p.v;
    if (count >= 8) {
      __m128i rlo = _mm_set_epi32(rr + 3 * dr, rr + 2 * dr, rr + dr, rr);
      __m128i rhi =
          _mm_set_epi32(rr + 7 * dr, rr + 6 * dr, rr + 5 * dr, rr + 4 * dr);
      __m128i glo = _mm_set_epi32(gg + 3 * dg, gg + 2 * dg, gg + dg, gg);
      __m128i ghi =
          _mm_set_epi32(gg + 7 * dg, gg + 6 * dg, gg + 5 * dg, gg + 4 * dg);
      __m128i blo = _mm_set_epi32(bb + 3 * db, bb + 2 * db, bb + db, bb);
      __m128i bhi =
          _mm_set_epi32(bb + 7 * db, bb + 6 * db, bb + 5 * db, bb + 4 * db);
      __m128i dr8 = _mm_set1_epi32(8 * dr);
      __m128i dg8 = _mm_set1_epi32(8 * dg);
      __m128i db8 = _mm_set1_epi32(8 * db);
      __m128i const m1f = _mm_set1_epi16(0x1F);
      __m128i const m31 = _mm_set1_epi16(31);
      __m128i const alpha_mask = _mm_set1_epi16(-32768);
      __m128i const zero = _mm_setzero_si128();
      u32 const dst_base = (u32)(dst - tex.vram);
      bool const track_feedback =
          Depth == 2 && span_feedback_possible<Depth>(tex, p.y, p.x, p.count);
      bool const fast_u = !Window && !track_feedback &&
                          du == ((s64)1 << 16) && dv == 0 &&
                          (p.u & 0xFFFF) == 0 && (p.v & 0xFFFF) == 0;
      u16 const* fast_row = nullptr;
      u16 const* fast_clut_row = nullptr;
      if (fast_u) {
        s32 const vv = (s32)(p.v >> 16) & 0xFF;
        s32 const ty = (tex.page_y + vv) & (RASTER_HEIGHT - 1);
        fast_row = tex.vram + (iz)ty * RASTER_WIDTH;
        if constexpr (Depth == 1) {
          s32 const cy = tex.clut_y & (RASTER_HEIGHT - 1);
          fast_clut_row = tex.vram + (iz)cy * RASTER_WIDTH;
        }
      }
      for (; i + 7 < count; i += 8) {
        u16 texbuf[8];
        s64 const batch_u = u;
        s64 const batch_v = v;
        s32 const batch_r = rr;
        s32 const batch_g = gg;
        s32 const batch_b = bb;
        u32 const lo = dst_base + (u32)i;
        bool feedback = false;
        if (track_feedback) {
          for (s32 k = 0; k < 8; k++) {
            u32 read_tex;
            u32 read_clut;
            texbuf[k] = sample_texel_with_addr<Depth, Window>(
                tex, clut, (s32)(u >> 16), (s32)(v >> 16), &read_tex,
                &read_clut);
            feedback = feedback || ((read_tex - lo) < (u32)k);
            if constexpr (Depth != 0) {
              feedback = feedback || ((read_clut - lo) < (u32)k);
            }
            u += du;
            v += dv;
          }
        } else if (fast_u) {
          s32 uu = (s32)(u >> 16);
          if constexpr (Depth == 0) {
            u8 const* row = (u8 const*)fast_row;
            for (s32 k = 0; k < 8; k++) {
              s32 const ux = (uu + k) & 0xFF;
              s32 const byte_off =
                  (2 * tex.page_x + (ux >> 1)) & (2 * RASTER_WIDTH - 1);
              u8 const byte = row[byte_off];
              u32 const index = (ux & 1) ? (u32)(byte >> 4) : (u32)(byte & 0xF);
              texbuf[k] = clut[index];
            }
          } else if constexpr (Depth == 1) {
            u8 const* row = (u8 const*)fast_row;
            for (s32 k = 0; k < 8; k++) {
              s32 const ux = (uu + k) & 0xFF;
              s32 const byte_off =
                  (2 * tex.page_x + ux) & (2 * RASTER_WIDTH - 1);
              u32 const index = (u32)row[byte_off];
              s32 const cx = (tex.clut_x + (s32)index) & (RASTER_WIDTH - 1);
              texbuf[k] = fast_clut_row[cx];
            }
          } else {
            for (s32 k = 0; k < 8; k++) {
              s32 const ux = (uu + k) & 0xFF;
              s32 const tx = (tex.page_x + ux) & (RASTER_WIDTH - 1);
              texbuf[k] = fast_row[tx];
            }
          }
          u += du * 8;
          v += dv * 8;
        } else {
          for (s32 k = 0; k < 8; k++) {
            if constexpr (Depth == 0) {
              texbuf[k] = sample_texel_4bpp_cached<Window>(
                  tex, clut, (s32)(u >> 16), (s32)(v >> 16));
            } else {
              texbuf[k] = sample_texel_depth<Depth, Window>(
                  tex, (s32)(u >> 16), (s32)(v >> 16));
            }
            u += du;
            v += dv;
          }
        }
        if (feedback) {
          // A destination write in this batch would have changed a later
          // sample's source in the scalar walker; replay the batch in order.
          u = batch_u;
          v = batch_v;
          rr = batch_r;
          gg = batch_g;
          bb = batch_b;
          for (s32 k = 0; k < 8; k++) {
            u16 texel;
            if constexpr (Depth == 0) {
              texel = sample_texel_4bpp_cached<Window>(
                  tex, clut, (s32)(u >> 16), (s32)(v >> 16));
            } else {
              texel = sample_texel_depth<Depth, Window>(tex, (s32)(u >> 16),
                                                        (s32)(v >> 16));
            }
            if (texel != 0) {
              u32 crv = clamp_u8(rr >> 8);
              u32 cgv = clamp_u8(gg >> 8);
              u32 cbv = clamp_u8(bb >> 8);
              u32 r5 = shade_channel5(texel & 0x1F, crv);
              u32 g5 = shade_channel5((texel >> 5) & 0x1F, cgv);
              u32 b5 = shade_channel5((texel >> 10) & 0x1F, cbv);
              dst[i + k] =
                  (u16)(r5 | (g5 << 5) | (b5 << 10) | (texel & 0x8000));
            }
            u += du;
            v += dv;
            rr += dr;
            gg += dg;
            bb += db;
          }
          i += 8;
          break;
        }
        __m128i t = _mm_loadu_si128((__m128i const*)texbuf);
        __m128i tr = expand5_vec(_mm_and_si128(t, m1f));
        __m128i tg = expand5_vec(_mm_and_si128(_mm_srli_epi16(t, 5), m1f));
        __m128i tb = expand5_vec(_mm_and_si128(_mm_srli_epi16(t, 10), m1f));
        __m128i cr = clamp_color8_vec(rlo, rhi);
        __m128i cg = clamp_color8_vec(glo, ghi);
        __m128i cb = clamp_color8_vec(blo, bhi);
        // ((tex8 * color8) >> 7 clamped to 255) >> 3 equals
        // min(31, (tex8 * color8) >> 10); the product fits 16-bit unsigned.
        __m128i r5 =
            _mm_min_epi16(_mm_srli_epi16(_mm_mullo_epi16(tr, cr), 10), m31);
        __m128i g5 =
            _mm_min_epi16(_mm_srli_epi16(_mm_mullo_epi16(tg, cg), 10), m31);
        __m128i b5 =
            _mm_min_epi16(_mm_srli_epi16(_mm_mullo_epi16(tb, cb), 10), m31);
        __m128i front = _mm_or_si128(
            r5, _mm_or_si128(_mm_slli_epi16(g5, 5), _mm_slli_epi16(b5, 10)));
        front = _mm_or_si128(front, _mm_and_si128(t, alpha_mask));
        __m128i back = _mm_loadu_si128((__m128i const*)(dst + i));
        __m128i transparent = _mm_cmpeq_epi16(t, zero);
        __m128i out = _mm_or_si128(_mm_andnot_si128(transparent, front),
                                   _mm_and_si128(transparent, back));
        _mm_storeu_si128((__m128i*)(dst + i), out);
        rlo = _mm_add_epi32(rlo, dr8);
        rhi = _mm_add_epi32(rhi, dr8);
        glo = _mm_add_epi32(glo, dg8);
        ghi = _mm_add_epi32(ghi, dg8);
        blo = _mm_add_epi32(blo, db8);
        bhi = _mm_add_epi32(bhi, db8);
        rr += 8 * dr;
        gg += 8 * dg;
        bb += 8 * db;
      }
    }
    for (; i < count; i++) {
      u16 texel;
      if constexpr (Depth == 0) {
        texel = sample_texel_4bpp_cached<Window>(tex, clut, (s32)(u >> 16),
                                                 (s32)(v >> 16));
      } else {
        texel = sample_texel_depth<Depth, Window>(tex, (s32)(u >> 16),
                                                  (s32)(v >> 16));
      }
      if (texel != 0) {
        u32 cr = clamp_u8(rr >> 8);
        u32 cg = clamp_u8(gg >> 8);
        u32 cb = clamp_u8(bb >> 8);
        u32 r5 = shade_channel5(texel & 0x1F, cr);
        u32 g5 = shade_channel5((texel >> 5) & 0x1F, cg);
        u32 b5 = shade_channel5((texel >> 10) & 0x1F, cb);
        dst[i] = (u16)(r5 | (g5 << 5) | (b5 << 10) | (texel & 0x8000));
      }
      u += du;
      v += dv;
      rr += dr;
      gg += dg;
      bb += db;
    }
    return;
  }
#endif

  s32 r = p.r;
  s32 g = p.g;
  s32 b = p.b;
  (void)r;
  (void)g;
  (void)b;
  s64 u = p.u;
  s64 v = p.v;
  for (s32 i = 0; i < count; i++) {
    u16 texel;
    if constexpr (Depth == 0) {
      texel = sample_texel_4bpp_cached<Window>(tex, clut, (s32)(u >> 16),
                                               (s32)(v >> 16));
    } else {
      texel = sample_texel_depth<Depth, Window>(tex, (s32)(u >> 16),
                                                (s32)(v >> 16));
    }
    if (texel != 0) {
      u32 tr8 = expand5(texel & 0x1F);
      u32 tg8 = expand5((texel >> 5) & 0x1F);
      u32 tb8 = expand5((texel >> 10) & 0x1F);

      if constexpr (Plain) {
        u32 cr = Flat ? (u32)p.r : clamp_u8(r >> 8);
        u32 cg = Flat ? (u32)p.g : clamp_u8(g >> 8);
        u32 cb = Flat ? (u32)p.b : clamp_u8(b >> 8);
        u32 r5 = shade_channel5(texel & 0x1F, cr);
        u32 g5 = shade_channel5((texel >> 5) & 0x1F, cg);
        u32 b5 = shade_channel5((texel >> 10) & 0x1F, cb);
        dst[i] = (u16)(r5 | (g5 << 5) | (b5 << 10) | (texel & 0x8000));
      } else {
        if (!raw_flag) {
          u32 cr = Flat ? (u32)p.r : clamp_u8(r >> 8);
          u32 cg = Flat ? (u32)p.g : clamp_u8(g >> 8);
          u32 cb = Flat ? (u32)p.b : clamp_u8(b >> 8);
          tr8 = (tr8 * cr) >> 7;
          tg8 = (tg8 * cg) >> 7;
          tb8 = (tb8 * cb) >> 7;
          if (tr8 > 255) {
            tr8 = 255;
          }
          if (tg8 > 255) {
            tg8 = 255;
          }
          if (tb8 > 255) {
            tb8 = 255;
          }
        }

        if (dither_flag) {
          iz d = (iz)((y & 3) * 4 + ((x + (u32)i) & 3));
          tr8 = clamp_u8((s32)tr8 + DITHER[d]);
          tg8 = clamp_u8((s32)tg8 + DITHER[d]);
          tb8 = clamp_u8((s32)tb8 + DITHER[d]);
        }

        u16 front = (u16)((tr8 >> 3) | ((tg8 >> 3) << 5) | ((tb8 >> 3) << 10));
        bool apply_semi = semi_flag && (texel & 0x8000) != 0;
        u16 back = dst[i];
        u16 out = apply_semi ? blend_semi(back, front, semi_mode) : front;
        if (mask_check) {
          out = (back & 0x8000) ? back : out;
        }
        if (mask_set) {
          out |= 0x8000;
        } else {
          out |= texel & 0x8000;
        }
        dst[i] = out;
        if (tag_on) {
          tag_dst[i] = tag;
        }
      }
    }

    // Every pixel advances the ramp and the texcoord, including pixels whose
    // texel is zero, so a skipped texel cannot shift the rest of the span.
    u += du;
    v += dv;
    if constexpr (!Flat) {
      r += dr;
      g += dg;
      b += db;
    }
  }
}

static SpanWriter select_span_textured_4bpp_flat(SpanParams const& p) {
  if (p.raw) {
    if (p.semi) {
      if (p.dither) {
        return &write_span_textured_t<0, false, true, false, 1, 1, 1, 0, 0>;
      }
      return &write_span_textured_t<0, false, true, false, 1, 1, 0, 0, 0>;
    }
    if (p.dither) {
      return &write_span_textured_t<0, false, true, false, 1, 0, 1, 0, 0>;
    }
    return &write_span_textured_t<0, false, true, false, 1, 0, 0, 0, 0>;
  }
  if (p.semi) {
    if (p.dither) {
      return &write_span_textured_t<0, false, true, false, 0, 1, 1, 0, 0>;
    }
    return &write_span_textured_t<0, false, true, false, 0, 1, 0, 0, 0>;
  }
  if (p.dither) {
    return &write_span_textured_t<0, false, true, false, 0, 0, 1, 0, 0>;
  }
  return &write_span_textured_t<0, false, true, false, 0, 0, 0, 0, 0>;
}

template <u32 Depth, bool Plain, bool Flat>
static SpanWriter select_span_textured_flags(SpanParams const& p,
                                             bool window) {
  if (window) {
    return &write_span_textured_t<Depth, Plain, Flat, true>;
  }
  return &write_span_textured_t<Depth, Plain, Flat, false>;
}

template <u32 Depth>
static SpanWriter select_gouraud_plain_writer(SpanParams const& p,
                                              bool window) {
  if (p.gouraud_vector_ok) {
    if (window) {
      return &write_span_textured_t<Depth, true, false, true, -1, -1, -1, -1,
                                    -1, 1>;
    }
    return &write_span_textured_t<Depth, true, false, false, -1, -1, -1, -1,
                                  -1, 1>;
  }
  if (window) {
    return &write_span_textured_t<Depth, true, false, true, -1, -1, -1, -1,
                                  -1, 0>;
  }
  return &write_span_textured_t<Depth, true, false, false, -1, -1, -1, -1,
                                -1, 0>;
}

static SpanWriter select_span_textured_writer(SpanParams const& p) {
  bool plain = !p.raw && !p.semi && !p.dither && !p.mask_check && !p.mask_set &&
               !p.tag_dst;
  bool window = p.tex.window;
  if (!plain && p.tex.depth == 0 && p.flat && !window && !p.mask_check &&
      !p.mask_set && !p.tag_dst) {
    return select_span_textured_4bpp_flat(p);
  }
  if (plain && !p.flat && p.tex.depth < 2) {
    if (p.tex.depth == 0) {
      return select_gouraud_plain_writer<0>(p, window);
    }
    return select_gouraud_plain_writer<1>(p, window);
  }
#define SELECT_DEPTH(Depth)                                                    \
  if (plain) {                                                                 \
    if (p.flat) {                                                              \
      return select_span_textured_flags<Depth, true, true>(p, window);         \
    }                                                                          \
    return select_span_textured_flags<Depth, true, false>(p, window);          \
  }                                                                            \
  if (p.flat) {                                                                \
    return select_span_textured_flags<Depth, false, true>(p, window);          \
  }                                                                            \
  return select_span_textured_flags<Depth, false, false>(p, window);
  switch (p.tex.depth) {
  case 0:
    SELECT_DEPTH(0)
  case 1:
    SELECT_DEPTH(1)
  default:
    SELECT_DEPTH(2)
  }
#undef SELECT_DEPTH
}

static void write_span_textured(SpanParams const& p) {
  select_span_textured_writer(p)(p);
}

template <u32 Depth, bool Window>
static inline u32 sample_rect_row_index(TextureInfo const& tex, u16 const* row,
                                        s32 u) {
  s32 uu = u & 0xFF;
  if constexpr (Window) {
    uu = (s32)(((u32)uu & tex.mask_u) | tex.or_u);
  }
  if constexpr (Depth == 0) {
    // Four texels per halfword: the byte stream advances every two texels
    // and the low/high nibble alternates with uu's low bit.
    s32 byte_off = (2 * tex.page_x + (uu >> 1)) & (2 * RASTER_WIDTH - 1);
    u8 byte = ((u8 const*)row)[byte_off];
    return (uu & 1) ? (u32)(byte >> 4) : (u32)(byte & 0xFu);
  } else if constexpr (Depth == 1) {
    s32 byte_off = (2 * tex.page_x + uu) & (2 * RASTER_WIDTH - 1);
    return ((u8 const*)row)[byte_off];
  } else {
    s32 tx = (tex.page_x + uu) & (RASTER_WIDTH - 1);
    return row[tx];
  }
}

// Axis-aligned plain textured rectangles dominate sprite-heavy scenes. The
// row walker hoists texture setup, palette/lut selection, and CLUT snapshots
// out of the per-row dispatch and advances an integer coordinate.
template <u32 Depth, bool Window>
static void draw_rect_textured_plain_t(u16* vram, RasterState const* state,
                                       RasterPrim const* prim, s32 x0, s32 y0,
                                       s32 left, s32 right, s32 top, s32 bottom,
                                       bool flip_x, bool flip_y,
                                       TextureInfo const& tex,
                                       u32 const* palette, u8 const* shade_lut,
                                       bool raw, bool neutral) {
  RowFilter const rows = make_row_filter(state);
  s32 step = flip_x ? -1 : 1;
  s32 u_start = (s32)prim->verts[0].u + (flip_x ? -(left - x0) : (left - x0));

  if constexpr (Depth == 0 || Depth == 1) {
    if (palette != nullptr) {
      if constexpr (!Window) {
        u32 const uu0 = (u32)u_start & 0xFFu;
        bool const no_wrap =
            Depth == 0
                ? (2 * tex.page_x + (s32)((uu0 + (u32)(right - left) - 1u) >> 1) <
                   2 * RASTER_WIDTH)
                : (2 * tex.page_x + (s32)uu0 + (right - left) <=
                   2 * RASTER_WIDTH);
        if (step > 0 && uu0 + (u32)(right - left) <= 256u && no_wrap) {
          for (s32 y = top; y < bottom; y++) {
            if (!row_enabled(rows, y)) {
              continue;
            }
            s32 v = (s32)prim->verts[0].v +
                    (flip_y ? -(y - y0) : (y - y0));
            s32 ty = (tex.page_y + (v & 0xFF)) & (RASTER_HEIGHT - 1);
            u16 const* row = tex.vram + (iz)ty * RASTER_WIDTH;
            u16* dst = vram + (iz)y * RASTER_WIDTH + left;
            s32 count = right - left;
            if constexpr (Depth == 0) {
              u8 const* bytes =
                  (u8 const*)row + 2 * tex.page_x + (uu0 >> 1);
              s32 i = 0;
              if ((uu0 & 1u) != 0 && count > 0) {
                u32 entry = palette[(*bytes++) >> 4];
                dst[0] = (entry & 0x10000u) ? dst[0] : (u16)entry;
                i = 1;
              }
              for (; i + 1 < count; i += 2) {
                u8 byte = *bytes++;
                u32 e0 = palette[byte & 0xFu];
                u32 e1 = palette[byte >> 4];
                dst[i] = (e0 & 0x10000u) ? dst[i] : (u16)e0;
                dst[i + 1] = (e1 & 0x10000u) ? dst[i + 1] : (u16)e1;
              }
              if (i < count) {
                u32 entry = palette[(*bytes) & 0xFu];
                dst[i] = (entry & 0x10000u) ? dst[i] : (u16)entry;
              }
            } else {
              u8 const* bytes =
                  (u8 const*)row + 2 * tex.page_x + uu0;
              for (s32 i = 0; i < count; i++) {
                u32 entry = palette[*bytes++];
                dst[i] = (entry & 0x10000u) ? dst[i] : (u16)entry;
              }
            }
          }
          return;
        }
      }
      for (s32 y = top; y < bottom; y++) {
        if (!row_enabled(rows, y)) {
          continue;
        }
        s32 v = (s32)prim->verts[0].v + (flip_y ? -(y - y0) : (y - y0));
        s32 vv = v & 0xFF;
        if constexpr (Window) {
          vv = (s32)(((u32)vv & tex.mask_v) | tex.or_v);
        }
        s32 ty = (tex.page_y + vv) & (RASTER_HEIGHT - 1);
        u16 const* row = tex.vram + (iz)ty * RASTER_WIDTH;
        u16* dst = vram + (iz)y * RASTER_WIDTH + left;
        s32 count = right - left;
        s32 u = u_start;
        for (s32 i = 0; i < count; i++) {
          u32 index = sample_rect_row_index<Depth, Window>(tex, row, u);
          u32 entry = palette[index];
          dst[i] = (entry & 0x10000u) ? dst[i] : (u16)entry;
          u += step;
        }
      }
      return;
    }
  }

  u16 const* clut_row = nullptr;
  u16 clut[16];
  if constexpr (Depth == 0) {
    u16 const* clut_source =
        tex.vram + (iz)(tex.clut_y & (RASTER_HEIGHT - 1)) * RASTER_WIDTH;
    for (u32 i = 0; i < 16; i++) {
      clut[i] = clut_source[(((u32)tex.clut_x + i) & (RASTER_WIDTH - 1))];
    }
  } else if constexpr (Depth == 1) {
    clut_row =
        tex.vram + (iz)(tex.clut_y & (RASTER_HEIGHT - 1)) * RASTER_WIDTH;
  }

  bool direct = raw || neutral;
  if (direct) {
    s32 const count = right - left;
    [[maybe_unused]] bool contiguous = false;
    [[maybe_unused]] s32 byte0 = 0;
    [[maybe_unused]] bool clut_linear = false;
    [[maybe_unused]] u16 const* clut_base = nullptr;
    if constexpr (Depth == 1) {
      clut_linear = tex.clut_x <= RASTER_WIDTH - 256;
      clut_base = clut_row + tex.clut_x;
      if constexpr (!Window) {
        s32 const uu0 = u_start & 0xFF;
        byte0 = 2 * tex.page_x + uu0;
        contiguous =
            step > 0
                ? (uu0 + count <= 256 && byte0 + count - 1 < 2 * RASTER_WIDTH)
                : (uu0 >= count - 1 && byte0 < 2 * RASTER_WIDTH &&
                   byte0 >= count - 1);
      }
    }
    for (s32 y = top; y < bottom; y++) {
      if (!row_enabled(rows, y)) {
        continue;
      }
      s32 v = (s32)prim->verts[0].v + (flip_y ? -(y - y0) : (y - y0));
      s32 vv = v & 0xFF;
      if constexpr (Window) {
        vv = (s32)(((u32)vv & tex.mask_v) | tex.or_v);
      }
      s32 ty = (tex.page_y + vv) & (RASTER_HEIGHT - 1);
      u16 const* row = tex.vram + (iz)ty * RASTER_WIDTH;
      u16* dst = vram + (iz)y * RASTER_WIDTH + left;
      s32 u = u_start;
      if constexpr (Depth == 1) {
        if (contiguous && clut_linear) {
          u8 const* texel_ptr = (u8 const*)row + byte0;
          for (s32 i = 0; i < count; i++) {
            u16 texel = clut_base[*texel_ptr];
            texel_ptr += step;
            if (texel != 0) {
              dst[i] = texel;
            }
          }
        } else if constexpr (Window) {
          if (clut_linear) {
            // The texture window keeps the low three bits of u, so mapped
            // texels stay contiguous inside each aligned 8-pixel group.
            s32 i = 0;
            s32 ru = u_start;
            while (i < count) {
              s32 uu = ru & 0xFF;
              s32 mapped = (s32)(((u32)uu & tex.mask_u) | tex.or_u);
              s32 off = (2 * tex.page_x + mapped) & (2 * RASTER_WIDTH - 1);
              s32 chunk;
              if (step > 0) {
                chunk = 8 - (uu & 7);
                s32 room = 2 * RASTER_WIDTH - off;
                if (chunk > room) {
                  chunk = room;
                }
              } else {
                chunk = (uu & 7) + 1;
                s32 room = off + 1;
                if (chunk > room) {
                  chunk = room;
                }
              }
              if (chunk > count - i) {
                chunk = count - i;
              }
              u8 const* texel_ptr = (u8 const*)row + off;
              for (s32 k = 0; k < chunk; k++) {
                u16 texel = clut_base[*texel_ptr];
                texel_ptr += step;
                if (texel != 0) {
                  dst[i++] = texel;
                } else {
                  i++;
                }
              }
              ru += step * chunk;
            }
          } else {
            for (s32 i = 0; i < count; i++) {
              u32 sample = sample_rect_row_index<Depth, Window>(tex, row, u);
              u16 texel =
                  clut_row[((u32)tex.clut_x + sample) & (RASTER_WIDTH - 1)];
              dst[i] = texel != 0 ? texel : dst[i];
              u += step;
            }
          }
        } else {
          for (s32 i = 0; i < count; i++) {
            u32 sample = sample_rect_row_index<Depth, Window>(tex, row, u);
            u16 texel =
                clut_row[((u32)tex.clut_x + sample) & (RASTER_WIDTH - 1)];
            dst[i] = texel != 0 ? texel : dst[i];
            u += step;
          }
        }
      } else {
        for (s32 i = 0; i < count; i++) {
          u32 sample = sample_rect_row_index<Depth, Window>(tex, row, u);
          u16 texel;
          if constexpr (Depth == 0) {
            texel = clut[sample];
          } else if constexpr (Depth == 1) {
            texel = clut_row[((u32)tex.clut_x + sample) & (RASTER_WIDTH - 1)];
          } else {
            texel = (u16)sample;
          }
          dst[i] = texel != 0 ? texel : dst[i];
          u += step;
        }
      }
    }
    return;
  }

  for (s32 y = top; y < bottom; y++) {
    if (!row_enabled(rows, y)) {
      continue;
    }
    s32 v = (s32)prim->verts[0].v + (flip_y ? -(y - y0) : (y - y0));
    s32 vv = v & 0xFF;
    if constexpr (Window) {
      vv = (s32)(((u32)vv & tex.mask_v) | tex.or_v);
    }
    s32 ty = (tex.page_y + vv) & (RASTER_HEIGHT - 1);
    u16 const* row = tex.vram + (iz)ty * RASTER_WIDTH;
    u16* dst = vram + (iz)y * RASTER_WIDTH + left;
    s32 count = right - left;
    s32 u = u_start;
    for (s32 i = 0; i < count; i++) {
      u32 sample = sample_rect_row_index<Depth, Window>(tex, row, u);
      u16 texel;
      if constexpr (Depth == 0) {
        texel = clut[sample];
      } else if constexpr (Depth == 1) {
        texel = clut_row[((u32)tex.clut_x + sample) & (RASTER_WIDTH - 1)];
      } else {
        texel = (u16)sample;
      }
      u32 tr8 = shade_lut[texel & 0x1F];
      u32 tg8 = shade_lut[32 + ((texel >> 5) & 0x1F)];
      u32 tb8 = shade_lut[64 + ((texel >> 10) & 0x1F)];
      u16 front = (u16)((tr8 >> 3) | ((tg8 >> 3) << 5) | ((tb8 >> 3) << 10));
      u16 out = (u16)(front | (texel & 0x8000));
      dst[i] = texel != 0 ? out : dst[i];
      u += step;
    }
  }
}

// Emits one clipped scanline. `p` carries the primitive-wide flags and texture;
// this fills in the interpolation start point for the span.
template <bool Textured, bool Gouraud>
static void draw_span(SpanParams& p, Triangle const& tri, u16* dst,
                      u16* tag_dst, s32 left, s32 y, s32 count,
                      SpanWriter writer) {
  p.dst = dst;
  p.tag_dst = tag_dst;
  p.count = count;
  p.x = left;
  p.y = y;

  if constexpr (Gouraud) {
    p.r = plane_value(tri.verts[0].r, tri.gr_dx, tri.gr_dy, left, y,
                      tri.verts[0].x, tri.verts[0].y);
    p.g = plane_value(tri.verts[0].g, tri.gg_dx, tri.gg_dy, left, y,
                      tri.verts[0].x, tri.verts[0].y);
    p.b = plane_value(tri.verts[0].b, tri.gb_dx, tri.gb_dy, left, y,
                      tri.verts[0].x, tri.verts[0].y);
  } else {
    p.r = tri.verts[0].r;
    p.g = tri.verts[0].g;
    p.b = tri.verts[0].b;
  }

  if constexpr (Textured) {
    p.u = span_texture_start(tri.gu_origin, tri.gu_dx, tri.gu_dy, left, y,
                             tri.x_min, tri.y_min);
    p.v = span_texture_start(tri.gv_origin, tri.gv_dx, tri.gv_dy, left, y,
                             tri.x_min, tri.y_min);
  }
  writer(p);
}

struct FlatTextureScratch {
  u32 palette[256];
  u8 shade_lut[96];
};

template <bool Textured, bool Gouraud>
static void draw_triangle_impl(u16* vram, RasterState const* state,
                               RasterPrim const* prim, iz i0, iz i1, iz i2,
                               FlatTextureScratch* scratch) {
  Triangle tri{};
  if (!setup_triangle<Textured, Gouraud>(state, prim, i0, i1, i2, &tri)) {
    return;
  }

  u32 tpage = effective_tpage(state, prim);
  TpageBits tpage_bits;
  tpage_bits.value = tpage;
  u32 semi_mode = (u32)tpage_bits.semi_mode;
  constexpr bool textured = Textured;
  bool raw = (prim->flags & PRIM_RAW) != 0;
  constexpr bool gouraud = Gouraud;
  bool dither = tpage_bits.dither != 0 && (gouraud || (textured && !raw));
  bool semi = (prim->flags & PRIM_SEMI) != 0;
  TextureInfo tex{};
  if (textured) {
    tex = make_texture(vram, tpage, prim->clut, state->tex_window.value);
  }

  RasterVertexEx v[3] = {tri.verts[0], tri.verts[1], tri.verts[2]};
  // Orient the edges so the interior is on the positive side of all three.
  if (edge_function(v[0], v[1], v[2].x, v[2].y) < 0) {
    RasterVertexEx tmp = v[1];
    v[1] = v[2];
    v[2] = tmp;
  }

  s32 tri_left = min_s32(v[0].x, min_s32(v[1].x, v[2].x));
  s32 tri_right = max_s32(v[0].x, max_s32(v[1].x, v[2].x));
  s32 tri_top = min_s32(v[0].y, min_s32(v[1].y, v[2].y));
  s32 tri_bottom = max_s32(v[0].y, max_s32(v[1].y, v[2].y));

  // The lower-right extent is exclusive: a polygon covers up to, not including,
  // its maximum coordinate.
  s32 x_begin = max_s32(tri_left, max_s32(state->area_left, 0));
  s32 x_end =
      min_s32(tri_right - 1, min_s32(state->area_right, RASTER_WIDTH - 1));
  s32 y_begin = max_s32(tri_top, max_s32(state->area_top, 0));
  s32 y_end =
      min_s32(tri_bottom - 1, min_s32(state->area_bottom, RASTER_HEIGHT - 1));
  if (x_begin > x_end || y_begin > y_end) {
    return;
  }

  ScanEdge edges[3];
  s32 edge_count = 0;
  if (!setup_scan_edges(v, &y_begin, &y_end, edges, &edge_count)) {
    return;
  }

  SpanParams span{
      .flat = !gouraud,
      .dither = dither,
      .semi = semi,
      .mask_set = state->mask_set != 0,
      .mask_check = state->mask_check != 0,
      .semi_mode = semi_mode,
      .tex = tex,
      .raw = raw,
      .scalar_reference = state->scalar_reference != 0,
      .tag = state->tag,
  };
  if constexpr (Gouraud) {
    span.dr = tri.gr_dx;
    span.dg = tri.gg_dx;
    span.db = tri.gb_dx;
  }
  if constexpr (Textured) {
    span.du = tri.gu_dx;
    span.dv = tri.gv_dx;
  }

  if constexpr (Textured && Gouraud) {
    if (tex.depth < 2) {
      bool const depth0_overlap =
          tex.depth == 0 &&
          rect_feedback_possible<0>(tex, x_begin, x_end, y_begin, y_end);
      bool const depth1_overlap =
          tex.depth == 1 &&
          rect_feedback_possible<1>(tex, x_begin, x_end, y_begin, y_end);
      span.gouraud_vector_ok = !(depth0_overlap || depth1_overlap);
    }
  }

  if constexpr (Textured && !Gouraud) {
    DCHECK(scratch != nullptr);
    u32* palette = scratch->palette;
    u8* shade_lut = scratch->shade_lut;
    // A palette folds the per-pixel CLUT read into a primitive-wide snapshot.
    // Keep the live lookup when the primitive writes the CLUT row itself: the
    // software span walker observes those writes in VRAM write order.
    bool clut_row_touched = tex.clut_y >= y_begin && tex.clut_y <= y_end;
    bool build_palette = !dither && tex.depth <= 1 && !clut_row_touched;
    if (tex.depth == 1) {
      u64 area = (u64)(x_end - x_begin + 1) * (u64)(y_end - y_begin + 1);
      build_palette = build_palette && area >= 512;
    }
    u32 cr = tri.verts[0].r;
    u32 cg = tri.verts[0].g;
    u32 cb = tri.verts[0].b;
    if (build_palette) {
      if (tex.depth == 0) {
        build_flat_palette<0>(tex, raw, cr, cg, cb, palette);
      } else {
        build_flat_palette<1>(tex, raw, cr, cg, cb, palette);
      }
      span.flat_palette = palette;
    } else {
      bool neutral = cr == 128 && cg == 128 && cb == 128;
      if (!raw && (dither || !neutral)) {
        build_shade_lut(cr, cg, cb, shade_lut);
        span.shade_lut = shade_lut;
      }
    }
  }

  // Opaque flat untextured triangles (and other spans with no effects) are a
  // plain solid fill; skip the per-row span dispatch and writer setup.
  constexpr bool flat_untextured = !Textured && !Gouraud;
  bool fast_fill = false;
  u16 fast_color = 0;
  if constexpr (flat_untextured) {
    if (!state->scalar_reference && !semi && !span.mask_set &&
        !span.mask_check && !state->tags) {
      fast_fill = true;
      fast_color =
          (u16)(((u32)tri.verts[0].r >> 3) | (((u32)tri.verts[0].g >> 3) << 5) |
                (((u32)tri.verts[0].b >> 3) << 10));
    }
  }

  SpanWriter writer = nullptr;
  if (!fast_fill) {
    writer = textured ? select_span_textured_writer(span)
                      : select_span_untextured_writer(span);
  }
  RowFilter const rows = make_row_filter(state);

  for (s32 y = y_begin; y <= y_end; y++) {
    // A triangle's covered pixels form one run per scanline. Each edge's
    // exact boundary gives the intersection interval without scanning from
    // the bounding box.
    s32 left = x_begin;
    s32 right = x_end;
    bool empty = false;
    for (s32 i = 0; i < edge_count; i++) {
      ScanEdge const& edge = edges[i];
      if (edge.upper) {
        // dy > 0: the edge excludes x >= boundary, so the last covered
        // integer column is ceil(boundary) - 1.
        s32 hi = edge.q - (edge.rem == 0 ? 1 : 0);
        if (hi < right) {
          right = hi;
        }
      } else {
        // dy < 0: the edge is a top-left edge and includes x == boundary.
        s32 lo = edge.q + (edge.rem != 0 ? 1 : 0);
        if (lo > left) {
          left = lo;
        }
      }
      if (left > right) {
        empty = true;
        break;
      }
    }
    if (!empty && row_enabled(rows, y)) {
      u16* dst = vram + (iz)y * RASTER_WIDTH + left;
      if constexpr (flat_untextured) {
        if (fast_fill) {
          fill_span_solid(dst, right - left + 1, fast_color);
        } else {
          u16* tag_dst =
              state->tags ? state->tags + (iz)y * RASTER_WIDTH + left : nullptr;
          draw_span<Textured, Gouraud>(span, tri, dst, tag_dst, left, y,
                                       right - left + 1, writer);
        }
      } else {
        u16* tag_dst =
            state->tags ? state->tags + (iz)y * RASTER_WIDTH + left : nullptr;
        draw_span<Textured, Gouraud>(span, tri, dst, tag_dst, left, y,
                                     right - left + 1, writer);
      }
    }
    for (s32 i = 0; i < edge_count; i++) {
      advance_scan_edge(&edges[i]);
    }
  }
}

template <bool Textured, bool Gouraud>
static void draw_triangle_t(u16* vram, RasterState const* state,
                            RasterPrim const* prim, iz i0, iz i1, iz i2) {
  if constexpr (Textured && !Gouraud) {
    FlatTextureScratch scratch;
    draw_triangle_impl<Textured, Gouraud>(vram, state, prim, i0, i1, i2,
                                          &scratch);
  } else {
    draw_triangle_impl<Textured, Gouraud>(vram, state, prim, i0, i1, i2,
                                          nullptr);
  }
}

static void draw_triangle(u16* vram, RasterState const* state,
                          RasterPrim const* prim, iz i0, iz i1, iz i2) {
  bool textured = (prim->flags & PRIM_TEXTURED) != 0;
  bool gouraud = (prim->flags & PRIM_GOURAUD) != 0;
  if (textured && gouraud) {
    draw_triangle_t<true, true>(vram, state, prim, i0, i1, i2);
  } else if (textured) {
    draw_triangle_t<true, false>(vram, state, prim, i0, i1, i2);
  } else if (gouraud) {
    draw_triangle_t<false, true>(vram, state, prim, i0, i1, i2);
  } else {
    draw_triangle_t<false, false>(vram, state, prim, i0, i1, i2);
  }
}

static void draw_rect_textured_impl(
    u16* vram, RasterState const* state, RasterPrim const* prim, s32 x0, s32 y0,
    s32 left, s32 right, s32 top, s32 bottom, bool flip_x, bool flip_y,
    TextureInfo const& tex, bool raw, bool semi) {
  u32 semi_mode = (u32)state->tpage.semi_mode;
  SpanParams span{
      .flat = true,
      .dither = false,
      .semi = semi,
      .mask_set = state->mask_set != 0,
      .mask_check = state->mask_check != 0,
      .semi_mode = semi_mode,
      .r = prim->verts[0].r,
      .g = prim->verts[0].g,
      .b = prim->verts[0].b,
      .dr = 0,
      .dg = 0,
      .db = 0,
      .tex = tex,
      .raw = raw,
      .scalar_reference = state->scalar_reference != 0,
      .tag = state->tag,
  };

  FlatTextureScratch scratch;
  bool clut_row_touched = tex.clut_y >= top && tex.clut_y < bottom;
  bool build_palette = false;
  if (tex.depth <= 1) {
    // Snapshotting the CLUT is only equivalent while the rectangle does not
    // overwrite the CLUT row it samples from (see draw_triangle_impl).
    build_palette = !clut_row_touched;
    if (tex.depth == 1) {
      build_palette = build_palette &&
                      (u64)(right - left) * (u64)(bottom - top) >= 512;
    }
    if (build_palette) {
      u32 cr = prim->verts[0].r;
      u32 cg = prim->verts[0].g;
      u32 cb = prim->verts[0].b;
      if (tex.depth == 0) {
        build_flat_palette<0>(tex, raw, cr, cg, cb, scratch.palette);
      } else {
        build_flat_palette<1>(tex, raw, cr, cg, cb, scratch.palette);
      }
      span.flat_palette = scratch.palette;
    }
  }
  u32 cr = prim->verts[0].r;
  u32 cg = prim->verts[0].g;
  u32 cb = prim->verts[0].b;
  bool neutral = cr == 128 && cg == 128 && cb == 128;
  if (!raw && span.flat_palette == nullptr && !neutral) {
    build_shade_lut(cr, cg, cb, scratch.shade_lut);
    span.shade_lut = scratch.shade_lut;
  }

  if (!state->scalar_reference && !semi && !span.mask_set && !span.mask_check &&
      !state->tags && !(tex.depth == 0 && clut_row_touched)) {
    bool window = tex.window;
#define DRAW_RECT_PLAIN(Depth, Window)                                         \
  draw_rect_textured_plain_t<Depth, Window>(                                   \
      vram, state, prim, x0, y0, left, right, top, bottom, flip_x, flip_y,     \
      tex, span.flat_palette, span.shade_lut, raw, neutral)
    if (window) {
      switch (tex.depth) {
      case 0:
        DRAW_RECT_PLAIN(0, true);
        break;
      case 1:
        DRAW_RECT_PLAIN(1, true);
        break;
      default:
        DRAW_RECT_PLAIN(2, true);
        break;
      }
    } else {
      switch (tex.depth) {
      case 0:
        DRAW_RECT_PLAIN(0, false);
        break;
      case 1:
        DRAW_RECT_PLAIN(1, false);
        break;
      default:
        DRAW_RECT_PLAIN(2, false);
        break;
      }
    }
#undef DRAW_RECT_PLAIN
    return;
  }

  SpanWriter writer = select_span_textured_writer(span);
  RowFilter const rows = make_row_filter(state);
  for (s32 y = top; y < bottom; y++) {
    if (!row_enabled(rows, y)) {
      continue;
    }
    span.dst = vram + (iz)y * RASTER_WIDTH + left;
    span.tag_dst =
        state->tags ? state->tags + (iz)y * RASTER_WIDTH + left : nullptr;
    span.count = right - left;
    span.x = left;
    span.y = y;
    s32 u = (s32)prim->verts[0].u + (flip_x ? -(left - x0) : (left - x0));
    s32 v = (s32)prim->verts[0].v + (flip_y ? -(y - y0) : (y - y0));
    span.u = (s64)u << 16;
    span.v = (s64)v << 16;
    span.du = flip_x ? -65536 : 65536;
    span.dv = 0;
    writer(span);
  }
}

static void draw_rect(u16* vram, RasterState const* state,
                      RasterPrim const* prim) {
  s32 x0 = prim->verts[0].x + state->offset_x;
  s32 y0 = prim->verts[0].y + state->offset_y;
  s32 w = (s32)prim->size_x;
  s32 h = (s32)prim->size_y;
  if (w <= 0 || h <= 0) {
    return;
  }

  s32 left = max_s32(x0, max_s32(state->area_left, 0));
  s32 right = min_s32(x0 + w, min_s32(state->area_right + 1, RASTER_WIDTH));
  s32 top = max_s32(y0, max_s32(state->area_top, 0));
  s32 bottom = min_s32(y0 + h, min_s32(state->area_bottom + 1, RASTER_HEIGHT));
  if (left >= right || top >= bottom) {
    return;
  }

  RowFilter const rows = make_row_filter(state);
  bool textured = (prim->flags & PRIM_TEXTURED) != 0;
  bool raw = (prim->flags & PRIM_RAW) != 0;
  bool semi = (prim->flags & PRIM_SEMI) != 0;
  bool flip_x = (prim->flags & PRIM_FLIP_X) != 0;
  bool flip_y = (prim->flags & PRIM_FLIP_Y) != 0;

  if (textured) {
    TextureInfo tex =
        make_texture(vram, state->tpage.value, prim->clut,
                     state->tex_window.value);
    draw_rect_textured_impl(vram, state, prim, x0, y0, left, right, top,
                            bottom, flip_x, flip_y, tex, raw, semi);
    return;
  }

  if (!state->scalar_reference && !semi && !state->mask_set &&
      !state->mask_check && !state->tags) {
    u16 color = (u16)(((u32)prim->verts[0].r >> 3) |
                      (((u32)prim->verts[0].g >> 3) << 5) |
                      (((u32)prim->verts[0].b >> 3) << 10));
    for (s32 y = top; y < bottom; y++) {
      if (!row_enabled(rows, y)) {
        continue;
      }
      fill_span_solid(vram + (iz)y * RASTER_WIDTH + left, right - left, color);
    }
    return;
  }

  u32 semi_mode = (u32)state->tpage.semi_mode;
  SpanParams span{
      .flat = true,
      .dither = false,
      .semi = semi,
      .mask_set = state->mask_set != 0,
      .mask_check = state->mask_check != 0,
      .semi_mode = semi_mode,
      .r = prim->verts[0].r,
      .g = prim->verts[0].g,
      .b = prim->verts[0].b,
      .dr = 0,
      .dg = 0,
      .db = 0,
      .scalar_reference = state->scalar_reference != 0,
      .tag = state->tag,
  };
  SpanWriter writer = select_span_untextured_writer(span);
  for (s32 y = top; y < bottom; y++) {
    if (!row_enabled(rows, y)) {
      continue;
    }
    span.dst = vram + (iz)y * RASTER_WIDTH + left;
    span.tag_dst =
        state->tags ? state->tags + (iz)y * RASTER_WIDTH + left : nullptr;
    span.count = right - left;
    span.x = left;
    span.y = y;
    writer(span);
  }
}

static s32 abs_s32(s32 value) { return value < 0 ? -value : value; }

template <bool ScalarReference>
static void raster_draw_line_t(u16* vram, RasterState const* state, s32 x0,
                               s32 y0, s32 x1, s32 y1, u32 color0, u32 color1,
                               bool gouraud, bool semi) {
  if (!vram || !state) {
    return;
  }

  x0 += state->offset_x;
  y0 += state->offset_y;
  x1 += state->offset_x;
  y1 += state->offset_y;

  s32 dx = abs_s32(x1 - x0);
  s32 dy = abs_s32(y1 - y0);
  // ps1_docs/gpu/render-line-commands.md: lines beyond these spans are not
  // rendered.
  if (dx > 1023 || dy > 511) {
    return;
  }

  s32 left = max_s32(state->area_left, 0);
  s32 right = min_s32(state->area_right + 1, RASTER_WIDTH);
  s32 top = max_s32(state->area_top, 0);
  s32 bottom = min_s32(state->area_bottom + 1, RASTER_HEIGHT);

  Gp0WordBits color0_bits;
  color0_bits.value = color0;
  Gp0WordBits color1_bits;
  color1_bits.value = color1;
  s32 r0 = (s32)(u32)color0_bits.red;
  s32 g0 = (s32)(u32)color0_bits.green;
  s32 b0 = (s32)(u32)color0_bits.blue;
  s32 r1 = (s32)(u32)color1_bits.red;
  s32 g1 = (s32)(u32)color1_bits.green;
  s32 b1 = (s32)(u32)color1_bits.blue;
  bool dither = state->tpage.dither != 0;
  u32 semi_mode = (u32)state->tpage.semi_mode;
  bool const mask_check = state->mask_check != 0;
  bool const mask_set = state->mask_set != 0;
  u16* const tags = state->tags;
  u16 const tag = state->tag;
  RowFilter const rows = make_row_filter(state);

  s32 step_x = x0 < x1 ? 1 : -1;
  s32 step_y = y0 < y1 ? 1 : -1;
  s32 delta_x = dx;
  s32 delta_y = -dy;
  s32 err = delta_x + delta_y;
  s32 steps = delta_x > -delta_y ? delta_x : -delta_y;

  // Exact incremental quotient/remainder for Gouraud channels. Splitting the
  // first step into floor/trunc quotient and remainder reproduces C++ signed
  // truncation for positive and negative deltas without per-pixel divides.
  s32 base_steps = steps > 0 ? steps : 1;
  s32 rq = 0;
  s32 gq = 0;
  s32 bq = 0;
  s32 r_step_q = 0;
  s32 g_step_q = 0;
  s32 b_step_q = 0;
  s32 r_rem = 0;
  s32 g_rem = 0;
  s32 b_rem = 0;
  s32 r_step_rem = 0;
  s32 g_step_rem = 0;
  s32 b_step_rem = 0;
  if (gouraud) {
    if constexpr (!ScalarReference) {
      s32 dr = r1 - r0;
      s32 dg = g1 - g0;
      s32 db = b1 - b0;
      r_step_q = dr / base_steps;
      g_step_q = dg / base_steps;
      b_step_q = db / base_steps;
      r_step_rem = dr % base_steps;
      g_step_rem = dg % base_steps;
      b_step_rem = db % base_steps;
    }
  }
  (void)r_step_q;
  (void)g_step_q;
  (void)b_step_q;

  for (s32 i = 0;; i++) {
    if (x0 >= left && x0 < right && y0 >= top && y0 < bottom &&
        row_enabled(rows, y0)) {
      s32 r;
      s32 g;
      s32 b;
      if constexpr (ScalarReference) {
        r = gouraud ? r0 + ((r1 - r0) * i) / base_steps : r0;
        g = gouraud ? g0 + ((g1 - g0) * i) / base_steps : g0;
        b = gouraud ? b0 + ((b1 - b0) * i) / base_steps : b0;
      } else if (gouraud) {
        r = r0 + rq;
        g = g0 + gq;
        b = b0 + bq;
      } else {
        r = r0;
        g = g0;
        b = b0;
      }
      if (dither) {
        iz d = (iz)((y0 & 3) * 4 + (x0 & 3));
        r = (s32)clamp_u8(r + DITHER[d]);
        g = (s32)clamp_u8(g + DITHER[d]);
        b = (s32)clamp_u8(b + DITHER[d]);
      }
      u16* dst = vram + (iz)y0 * RASTER_WIDTH + x0;
      if (!mask_check || (dst[0] & 0x8000) == 0) {
        u16 color =
            (u16)(((u32)r >> 3) | (((u32)g >> 3) << 5) | (((u32)b >> 3) << 10));
        if (semi) {
          color = blend_semi(dst[0], color, semi_mode);
        }
        if (mask_set) {
          color |= 0x8000;
        }
        dst[0] = color;
        if (tags) {
          tags[(iz)y0 * RASTER_WIDTH + x0] = tag;
        }
      }
    }

    if (x0 == x1 && y0 == y1) {
      break;
    }
    if constexpr (!ScalarReference) {
      if (gouraud) {
        rq += r_step_q;
        gq += g_step_q;
        bq += b_step_q;
        r_rem += r_step_rem;
        g_rem += g_step_rem;
        b_rem += b_step_rem;
        if (r_rem >= base_steps) {
          r_rem -= base_steps;
          rq++;
        } else if (r_rem <= -base_steps) {
          r_rem += base_steps;
          rq--;
        }
        if (g_rem >= base_steps) {
          g_rem -= base_steps;
          gq++;
        } else if (g_rem <= -base_steps) {
          g_rem += base_steps;
          gq--;
        }
        if (b_rem >= base_steps) {
          b_rem -= base_steps;
          bq++;
        } else if (b_rem <= -base_steps) {
          b_rem += base_steps;
          bq--;
        }
      }
    }
    s32 e2 = 2 * err;
    if (e2 >= delta_y) {
      err += delta_y;
      x0 += step_x;
    }
    if (e2 <= delta_x) {
      err += delta_x;
      y0 += step_y;
    }
  }
}

s64 raster_test_exact_div(s64 num, s32 denom) {
  return exact_div_trunc(make_exact_div(denom), num);
}

void raster_test_floor_divmod(s64 num, s32 denom, s32* q, s32* rem) {
  floor_divmod(num, denom, q, rem);
}

void raster_draw_line(u16* vram, RasterState const* state, s32 x0, s32 y0,
                      s32 x1, s32 y1, u32 color0, u32 color1, bool gouraud,
                      bool semi) {
  if (state && state->scalar_reference != 0) {
    raster_draw_line_t<true>(vram, state, x0, y0, x1, y1, color0, color1,
                             gouraud, semi);
  } else {
    raster_draw_line_t<false>(vram, state, x0, y0, x1, y1, color0, color1,
                              gouraud, semi);
  }
}

void raster_draw(u16* vram, RasterState const* state, RasterPrim const* prim) {
  if (!vram || !state || !prim) {
    return;
  }

  switch (prim->kind) {
  case PrimKind::Triangle: {
    RasterVertexEx verts[3];
    for (iz i = 0; i < 3; i++) {
      verts[i].x = prim->verts[i].x + state->offset_x;
      verts[i].y = prim->verts[i].y + state->offset_y;
    }
    if (!triangle_edges_ok(verts)) {
      return;
    }
    draw_triangle(vram, state, prim, 0, 1, 2);
    break;
  }
  case PrimKind::Quad: {
    RasterVertexEx verts[4];
    for (iz i = 0; i < 4; i++) {
      verts[i].x = prim->verts[i].x + state->offset_x;
      verts[i].y = prim->verts[i].y + state->offset_y;
    }
    if (!quad_edges_ok(verts)) {
      return;
    }
    draw_triangle(vram, state, prim, 0, 1, 2);
    draw_triangle(vram, state, prim, 1, 2, 3);
    break;
  }
  case PrimKind::Rect:
    draw_rect(vram, state, prim);
    break;
  }
}
