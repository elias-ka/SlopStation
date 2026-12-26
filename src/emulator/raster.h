#pragma once

#include "base.h"
#include "bit_field.h"

// The rasterizer targets the hardware frame buffer directly.
// ps1_docs/gpu/video-memory-vram.md
inline constexpr s32 RASTER_WIDTH = 1024;
inline constexpr s32 RASTER_HEIGHT = 512;

// GP0(E1h) draw mode ("TPage") and GP0(E2h) texture window layouts.
// ps1_docs/gpu/rendering-attributes.md. Bit 11 (page_y2) selects the second
// VRAM bank on 2 MB models; the 1 MB model here ignores it. Bits 12-13 are
// the textured-rectangle flip flags.
union TpageBits {
  u32 value;
  BitField<0, 4, u32> page_x;
  BitField<4, 1, u32> page_y;
  BitField<5, 2, u32> semi_mode;
  BitField<7, 2, u32> color_depth;
  BitField<9, 1, u32> dither;
  BitField<10, 1, u32> drawing_allowed;
  BitField<11, 1, u32> page_y2;
  BitField<12, 1, u32> flip_x;
  BitField<13, 1, u32> flip_y;
};

union TexWindowBits {
  u32 value;
  BitField<0, 5, u32> mask_x;
  BitField<5, 5, u32> mask_y;
  BitField<10, 5, u32> offset_x;
  BitField<15, 5, u32> offset_y;
};

// Immutable snapshot of the draw registers that apply to one primitive.
// Field meanings mirror GP0(E1h)..GP0(E6h); see
// ps1_docs/gpu/rendering-attributes.md.
struct RasterState {
  TpageBits tpage;
  TexWindowBits tex_window;
  s32 offset_x;
  s32 offset_y;
  s32 area_left;
  s32 area_top;
  s32 area_right;
  s32 area_bottom;
  u8 mask_set;
  u8 mask_check;
  // GP0(E1) DFE and GP1(08) interlace + GPUSTAT.31; with DFE=0 in 480i the
  // row whose parity matches the field bit is not drawn.
  u8 dfe;
  u8 interlace;
  u8 field_bit;
  // Optional per-pixel writer tags for the GPU command trace: one u16 per
  // written pixel holding `tag`, the ordinal of the command that drew it. Null
  // unless tracing is enabled, so the rasterizer pays one branch per pixel.
  u16* tags;
  u16 tag;
  // Differential-test selector: when set, render through the scalar reference
  // formula instead of vector/fast paths. Always zero for normal GPU draws.
  u8 scalar_reference;
};

enum class PrimKind : u8 {
  Triangle,
  Quad,
  Rect,
};

// Opcode flag bits, named after the fields in
// ps1_docs/gpu/render-polygon-commands.md and render-rectangle-commands.md.
enum : u16 {
  PRIM_TEXTURED = 1 << 0, // TME
  PRIM_RAW = 1 << 1,      // TGE
  PRIM_SEMI = 1 << 2,     // ABE
  PRIM_GOURAUD = 1 << 3,  // IIP
  PRIM_FLIP_X = 1 << 4,   // Rectangle texture X flip
  PRIM_FLIP_Y = 1 << 5,   // Rectangle texture Y flip
};

// A vertex as it arrives on the wire, after the 11-bit fields are sign
// extended. The drawing offset, clipping, and interpolation happen in the
// rasterizer.
struct RasterVertex {
  s32 x;
  s32 y;
  u8 r;
  u8 g;
  u8 b;
  u8 u;
  u8 v;
};

// GP0 packet word layouts: the command word carries a 0x00BBGGRR color in
// its low 24 bits under the command byte; vertex words carry two 11-bit
// signed coordinates. ps1_docs/gpu/render-polygon-commands.md,
// render-line-commands.md, render-rectangle-commands.md
union Gp0WordBits {
  u32 value;
  BitField<0, 8, u32> red;
  BitField<8, 8, u32> green;
  BitField<16, 8, u32> blue;
  BitField<24, 8, u32> command;
};

union VertexWordBits {
  u32 value;
  BitField<0, 11, s32> x;
  BitField<16, 11, s32> y;
};

// The largest rendering primitive is a quad, which becomes two triangles.
// `clut` and `tpage` are the packed packet attributes; `tpage` is ignored for
// rectangles, which take their page from RasterState.
struct RasterPrim {
  PrimKind kind;
  u16 flags;
  u8 count;
  u16 clut;
  u16 tpage;
  u16 size_x; // rectangles only
  u16 size_y; // rectangles only
  RasterVertex verts[4];
};

// Renders one primitive into the 1024x512 15-bit frame buffer. The rasterizer
// allocates nothing and writes directly into VRAM.
void raster_draw(u16* vram, RasterState const* state, RasterPrim const* prim);

// Test hooks for the raster arithmetic differential checks: exact
// reciprocal-multiply division and floor-quotient edge setup.
s64 raster_test_exact_div(s64 num, s32 denom);
void raster_test_floor_divmod(s64 num, s32 denom, s32* q, s32* rem);

// Renders one line segment with the drawing offset and inclusive drawing-area
// clip applied. Colors are 0x00BBGGRR. ps1_docs/gpu/render-line-commands.md
void raster_draw_line(u16* vram, RasterState const* state, s32 x0, s32 y0,
                      s32 x1, s32 y1, u32 color0, u32 color1, bool gouraud,
                      bool semi);
