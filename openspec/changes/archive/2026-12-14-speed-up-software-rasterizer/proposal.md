# Proposal

## Why

The software rasterizer is the largest non-CPU cost in Crash Bandicoot and
Symphony of the Night, and no single 10x change existed in the tree. Temporary
profiling of the shipped rasterizer showed two dominant costs:

- Large untextured triangles spent nearly half of raster time scanning each
  scanline from the bounding-box edges with repeated `pixel_covered` tests.
- Flat textured sprites paid per-pixel modulation and a per-row span dispatch
  even when all pixels shared one constant color, and Gouraud spans paid
  per-pixel modulation, blend, and alias-forced reloads.

## What Changes

- Replace the per-scanline coverage scan with an exact incremental edge walker
  (floor-quotient remainder stepper) preserving the top-left fill rule.
- Load span fields into locals before writers so destination stores cannot
  force reloads through the `SpanParams` reference.
- Fill plain flat spans directly, and vectorize untextured Gouraud/semi spans
  and dithered Gouraud/semi spans with SSE2.
- Pre-shade flat textured spans: a 16-entry 4bpp palette, a 256-entry 8bpp
  palette for larger primitives, per-channel 3x32 shade LUTs, and a direct copy
  path for raw or neutral modulation. Preserve VRAM feedback by disabling CLUT
  snapshots when the primitive can overwrite the sampled CLUT row.
- Add an axis-aligned plain textured-rectangle row walker with contiguous byte
  sampling for 8bpp and texture-window chunk walking.
- Vectorize plain 16bpp Gouraud modulation with SSE2, with an exact per-batch
  VRAM feedback check that replays affected batches scalar in write order.

Internal optimization, no guest-visible behavior change (`skip_specs: true`).

## Capabilities

### New Capabilities

- None.

### Modified Capabilities

- None. Rendered pixels, VRAM writes, CLUT/texture feedback ordering, masks,
  semi-transparency, dithering, and trace tags are unchanged.

## Impact

- `src/emulator/raster.cpp`: rasterizer setup, span writers, texture
  sampling, and SIMD fast paths.
- Verification: paired raster benchmark, full-machine game benchmark with
  byte-identical PPM output, GPU golden suite, ctest, and a randomized
  old-vs-new rasterizer differential fuzz (90,101 primitives identical).
