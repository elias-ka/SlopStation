# Design

## Context

See `proposal.md` - Why. `raster.cpp` already has SSE2 paths for untextured
Gouraud/semi spans, 16bpp plain Gouraud textured spans, solid fills, and
untextured dithering. The generic `write_span_textured_t` still handles 4bpp/8bpp
Gouraud spans in its scalar loop, and textured semi-transparent spans call
scalar `blend_semi` per pixel. `draw_triangle_t` computes setup once per
triangle but invokes `write_span_textured`/`write_span_untextured` per scanline;
the first call derives all mode flags and selects a template instantiation from
`SpanParams`. `SpanParams` embeds a `TextureInfo` copy and every
`write_span_textured_t` reloads fields from it. The 256-entry palette and
96-byte shade LUT are stack locals in `draw_triangle_t`.

The SVG-style hardware reference for coverage and blending is in
`ps1_docs/gpu/render-polygon-commands.md` and
`ps1_docs/gpu/rendering-attributes.md`: texel coordinates are integer-sampled
(no filtering), blending is per 5-bit channel with the documented modes,
dithering is indexed by `(y & 3, x & 3)`, and transparent texels leave the
destination unchanged.

## Goals / Non-Goals

**Goals:**

- Raise the hot textured/Gouraud/small-primitive paths by 2-5x while remaining
  bit-identical to the scalar reference for every flag combination.
- Reduce per-scanline and per-triangle fixed overhead for short spans.
- Keep SSE2 as the baseline x64 path; optional wider paths must be runtime
  dispatched and never change output.

**Non-Goals:**

- No change to primitive clipping, top-left rule, texture wrapping, CLUT rules,
  or VRAM feedback ordering.
- No GPU host transfer/display work (separate change).
- No new persistent buffers per triangle; any new scratch state must remain
  stack/local or preallocated in arena/static storage with a documented bound.

## Decisions

### D1. Vectorized 4bpp/8bpp Gouraud textured spans

Add a batch path for plain (no window/mask/tag/semi/raw; window may be a
template dimension) 4bpp and 8bpp Gouraud spans that follows the existing 16bpp
SSE2 pattern:

- sample eight texels into a small stack buffer using the existing 4bpp cached
  CLUT or 8bpp CLUT lookup (exact arithmetic and wrapping unchanged);
- detect destination feedback per batch exactly as the 16bpp path does by
  recording the sampled texture/CLUT halfword addresses and comparing against the
  destination range; on feedback, replay the batch scalar in pixel order;
- expand the eight 5-bit texel channels, compute the eight interpolated 8-bit
  modulation values from the running color planes, and apply the same
  `expand5 * color >> 10` clamp/multiply using SSE2 16-bit lanes;
- preserve the current transparency rule (`texel == 0` keeps destination) and
  alpha bit behavior.

Keep the scalar path as the fallback for flags not yet specialized; add the
generic scalar path as the differential oracle.

### D2. Vectorized semi-transparent textured blends

For flat textured/plain or palette-backed spans with `semi` enabled, process
eight pixels per batch with the existing `blend_semi_vec<Mode>` helper instead
of per-pixel `blend_semi`. The texel sample and texel-alpha gate (alpha bit
selects semi vs opaque) must be resolved per pixel before blending; precompute
two masks per batch (opaque vs semi) and blend only lanes selected by the texel
alpha, matching the scalar branch. For palette-backed flat spans, test/keep a
scalar palette gather and optimize branch/hoisting first; if an SSSE3/AVX2
runtime-dispatched palette lookup is added, it must be a fallback-safe
implementation selectable without raising the base compiler flags.

### D3. Per-primitive span dispatch and state hoisting

Split the primitive draw loop into a flat/untextured/Gouraud/textured helper
variant selected once per primitive. Inside a triangle helper:

- compute all mode flags (`plain/window/depth/flat/raw/semi/dither/mask/tag`)
  before the scanline loop;
- keep `TextureInfo`, palette/LUT pointers, and shading constants in locals
  rather than copying `TextureInfo` into `SpanParams` for every row;
- select the span-writer function/template once, then walk all scanlines with
  only the per-row `dst`, `count`, `x`, `y`, `u`, `v`, and color-plane updates;
- move palette/shade buffers out of the always-live stack frame into the
  specialized flat-textured helper (or a small `RasterScratch` passed from the
  caller) so untextured/Gouraud triangles do not reserve or zero them;
- preserve the existing `clut_row_touched` rule that disables palette snapshots
  when the primitive can overwrite the CLUT row.

This removes the per-scanline runtime dispatch chain that dominates short
spans while keeping the generated writer functions small and explicit.

### D4. Exact faster setup arithmetic

`setup_scan_edge` computes `floor_divmod` for `num/den` and `slope/den`, where
after edge-limit validation `x`/`y` and `dx`/`dy` fit small signed ranges and
the quotient/remainder fit 32-bit. Replace the 64-bit div/mod pair with a
proven-safe 32-bit path (or a checked fallback when inputs exceed the bound).
For triangle gradients (`gradient_x/y`, `texture_gradient`,
`plane_value_exact`), add an exact reciprocal-multiply division helper with
remainder correction, verified against signed 64-bit `/` for all reachable
`(num, denom)` pairs or a large randomized/exhaustive range; fall back to `/`
when the correction cannot prove the quotient. The output values and
truncation signs must match the current formulas exactly, not just visually.

### D5. Rectangle/sprites and Gouraud lines

For plain textured rectangles, hoist palette/LUT and texture state per rect as
already done in `draw_rect_textured_plain_t`, then add a tight contiguous-row
numeric loop that avoids per-pixel bounds/mode branches and reuses the 4bpp
palette and 8bpp CLUT snapshot. Add vector-friendly alpha handling for textured
rows where the palette has no transparency or a fast all-transparent check.
For `raster_draw_line` Gouraud interpolation, replace the three per-pixel
integer divisions with an exact incremental quotient/remainder walk (or a
fixed-point DDA validated to produce the identical truncation sequence for
positive and negative channel deltas).

### D6. Memory and lifetime

No new persistent rasterizer allocations are required. Small batch buffers
(`u16 texbuf[8]`, `make_dither_vec` offsets) remain stack-local. Palette and
shade LUT remain call-local in the specialized flat-textured helper and are
passed by pointer; if a shared scratch struct is introduced it lives in the
existing `Gpu`/machine arena object and is only used synchronously during
rasterization (single emulation thread).

## Risks / Trade-offs

- [Vectorized destination feedback differs from scalar VRAM write order] ->
  Reuse the 16bpp feedback-address check per batch and replay affected batches
  scalar; add randomized feedback tests where source/destination overlap.
- [Semi blend alpha gating differs per pixel] -> Compute per-lane alpha masks
  before blending and differential-test all four semi modes with mixed
  alpha/non-alpha texels.
- [Faster division changes an edge or gradient boundary] -> Gate each fast
  arithmetic path with exact range predicates and prove equality against the
  existing `/`/`%` formula over edge/vertex random tests and golden images;
  retain the original division fallback.
- [Hoisted dispatch increases template code size] -> Keep the template set
  bounded to existing flag dimensions; measure compile size/cold instruction
  footprint and keep generic scalar fallback.
- [Palette gather vectorization is not portable under baseline flags] -> Treat
  SSSE3/AVX2 as optional runtime-dispatched experiments with paired benchmark
  gates; fall back to optimized scalar gathering.
- [Golden image regressions] -> Run `slopstation_test_gpu --manifest
  roms/tests/gpu_tests.txt` after every rasterizer group and compare all
  existing golden outputs numerically.

## Migration Plan

Land in independent commits: (1) per-primitive dispatch/hoisting, (2) vector
4bpp/8bpp Gouraud + semi blends, (3) exact fast setup/line arithmetic, (4)
rectangle optimization and optional SIMD gather. Each commit keeps the scalar
reference path and can be reverted independently.
