# Proposal

## Why

The software rasterizer is the largest non-CPU subsystem in real game runs, and
several common paths remain scalar or pay heavy per-primitive/per-scanline
overhead. Current `slopstation_bench --path raster` measurements show textured
4bpp Gouraud spans at ~111 Mpx/s, textured 4bpp semi-transparent flat spans at
~195 Mpx/s, small flat triangles at ~4.3 Mtris/s, Gouraud small triangles at
~1.5 Mtris/s, and textured flat small triangles at ~1.4 Mtris/s. The archived
game profiles attribute 22-38% of total time to rasterization in Crash/SotN.

The largest contributors are:

- 4bpp/8bpp Gouraud textured spans run through the generic scalar loop; only
  16bpp plain Gouraud has an SSE2 batch path.
- Textured flat semi-transparent spans blend one pixel at a time even though
  the vector blend helper already exists for untextured spans.
- Triangle setup performs 64-bit divisions per edge and multiple divisions per
  gradient; short spans (archived Crash data averages 16.3 pixels) re-dispatch
  the span writer and reload `TextureInfo` on every scanline; `draw_triangle_t`
  carries a 1 KiB palette plus shade-LUT stack frame on every triangle.
- Plain textured rectangles/sprites and Gouraud line interpolation have scalar
  per-pixel loops, and palette/LUT setup is rebuilt per primitive where it could
  be hoisted or specialized.

## What Changes

- Add an SSE2 4bpp/8bpp Gouraud textured span path with the same per-batch
  destination-feedback replay rule as the existing 16bpp path, preserving
  texture window, dither, raw, semi, mask, tag, and transparency behavior.
- Vectorize semi-transparent blending in textured flat/palette span paths with
  SSE2; optimize palette-index sampling (branch hoisting/unrolling and, where a
  portable runtime-dispatched implementation is available, SSSE3/AVX2 table
  lookup without changing the baseline flags).
- Hoist per-scanline writer dispatch and mode selection to the primitive level,
  cache primitive-wide texture/color/LUT state, and split flat vs Gouraud
  triangle paths so unused palette/shade buffers and gradient work are avoided.
- Replace scan-edge 64-bit `/`/`%` steps with exact 32-bit or reciprocal-multiply
  division helpers (with a verified exact fallback), reducing small-triangle
  setup cost; preserve the floor-quotient edge rule and gradient truncation
  bit-for-bit.
- Add fast paths for plain textured rectangle rows/sprites that avoid per-pixel
  flag tests and redundant palette setup, and replace per-pixel Gouraud line
  division with an exact incremental DDA.
- Extend the raster microbenchmark and differential/golden verification coverage
  for the new paths.

Explicitly out of scope: GPU host transfers, VRAM upload/copy, display scanout
(covered by the device/GPU transfer change), new renderer backends, texture
filtering/bilinear changes, GPU timing changes, and changed clipping or coverage
rules. Also out of scope: MDEC, GTE, and CPU/JIT work.

Affected subsystem: software rasterizer (`src/emulator/raster.cpp`,
`src/emulator/raster.h`), GPU primitive setup (`src/emulator/gpu.cpp` call
sites), and `src/tools/benchmark.cpp`.

Hardware references: `ps1_docs/gpu/render-polygon-commands.md`,
`ps1_docs/gpu/render-rectangle-commands.md`,
`ps1_docs/gpu/render-line-commands.md`,
`ps1_docs/gpu/rendering-attributes.md`, `ps1_docs/gpu/misc.md` (dithering,
DFE), and `ps1_docs/gpu/video-memory-vram.md`.

## Capabilities

### New Capabilities

- None. This is an internal rasterizer performance change with no guest-visible
  output change; `.openspec.yaml` sets `skip_specs: true`.

### Modified Capabilities

- None. VRAM pixels, transparency, blending, masks, tags, dither, and display
  behavior must remain identical.

## Impact

- `src/emulator/raster.cpp`: span writers, triangle setup/draw, rectangle
  walkers, line rasterizer, palette/shade helpers.
- `src/emulator/raster.h` / `src/emulator/gpu.cpp`: primitive mode/state
  plumbing if needed for hoisted dispatch.
- `src/tools/benchmark.cpp`: additional raster benchmark cases and checksums.
- GPU golden-image and differential test harnesses: new cases for vector paths.
