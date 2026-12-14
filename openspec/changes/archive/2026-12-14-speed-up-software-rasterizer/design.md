# Design

## Context

The software rasterizer (`src/emulator/raster.cpp`) is the reference renderer.
Profiling a 3,000-field Crash Bandicoot run showed per-row coverage scans were
about 48% of raster time in menu/early scenes, textured 16x16 rectangles were
55% of primitive time, and untextured dithered Gouraud triangles were 30%.
Symphony of the Night's 1,500-field scene is dominated by large untextured
triangles.

## Goals / Non-Goals

**Goals:**

- Remove algorithmic waste (per-pixel bounding-box coverage scans).
- Specialize the dominant span shapes and vectorize uniform arithmetic.
- Keep every pixel bit-identical, including VRAM/CLUT self-feedback ordering.
- Prove the gain with paired raster medians and full-machine checks.

**Non-Goals:**

- No change to coverage rules, clipping, interpolation math, texture wrapping,
  masks, semi-transparency, dithering, tags, or line rendering.
- No GPU renderer or multithreading.
- No full flag-combination template explosion.

## Decisions

### D1 - Exact incremental edge walker

`ScanEdge` stores each non-horizontal edge's boundary x as an exact floor
quotient pair `q + rem/den`, initialized once per triangle with one division
for the initial value and one for the per-row step. Each scanline intersects
the half-lines and advances by add + conditional carry. Horizontal edges clip
the row range once. The top-left rule and inclusive/exclusive boundary forms
match `pixel_covered` bit-for-bit (verified by randomized differential fuzz).
Rejected: binary-searching each row or computing divisions per row.

### D2 - Defer to direct fast paths and avoid `SpanParams` copy

`draw_triangle_t` passes `SpanParams&` to `draw_span` instead of copying
~200 bytes per scanline; writers copy fields into locals at entry, which keeps
the by-value scalarization benefit without alias-driven reloads. Plain flat
untextured triangles and rectangles fill directly with the existing SSE2
`fill_span_solid`. Rejected: passing `SpanParams` by reference without local
copies (previously measured 23% regression from reloads).

### D3 - Flat texture palettes/LUTs with feedback guard

Flat textured spans fold constant modulation into one of:
- 4bpp: 16-entry pre-shaded palette (CLUT + modulation + alpha, bit 16 marks
  transparent), always built for 4bpp primitives.
- 8bpp: 256-entry palette only when the primitive area is >= 512 pixels;
  otherwise a 3x32 per-channel 8-bit shade LUT avoids full-palette build cost
  for 16x16 sprites while still replacing per-pixel expand/multiply/clamp.
- raw or neutral (`128` channel) no-dither: sample directly and copy.

A precomputed palette is only equivalent while the primitive does not write
the CLUT row it samples; when the clipped destination y range includes
`clut_y`, palette building is skipped and the live path is used. Scalar
palette/direct/LUT loops sample and write in pixel order, preserving texture
feedback. 8bpp rectangle rows use a contiguous byte stream derived from
`2*page_x + u` (the texture page bytes are linear in u), plus aligned
8-pixel chunks for texture windows.

### D4 - Bounded SSE2 arithmetic

- `fill_span_gouraud_solid_sse2` / `fill_span_gouraud_semi_sse2` process eight
  pixels (two 4x32-bit color ramps packed to 16-bit lanes) with optional
  dither offset vectors; `blend_semi_vec` implements all four 5-bit blend modes
  per lane.
- `fill_span_solid_semi_sse2` vectorizes flat semi spans.
- Plain 16bpp Gouraud modulation batches eight samples and uses
  `min(31, (expand5(texel5) * color8) >> 10)`, which is exactly the scalar
  `clamp((tex5*color)>>7,255)>>3`.
- 4bpp/8bpp Gouraud stays scalar: the sparse 8bpp benchmark and VRAM-feedback
  4bpp triangle regressed when batches had to be replayed; scalar local-copy
  paths still beat baseline by 1.2x/1.7x.
- Textured SIMD batches report sampled VRAM/CLUT addresses and detect whether
  an earlier destination write in the same 8-pixel batch would change a later
  sample. On a hit, the batch replays scalar in order and the rest of the span
  continues scalar. This preserves exact read-after-write feedback semantics.

## Measured Result

`tools/bench_raster_pairs.py` and full 16-case paired run, 5 alternating pairs
after 1 warmup, medians (Mpx/s):

| Case | Baseline | Candidate | Ratio |
| --- | ---: | ---: | ---: |
| textured 4bpp | 136.7 | 164.8 | 1.206x |
| textured 8bpp | 253.9 | 438.2 | 1.726x |
| textured 16bpp | 143.2 | 321.0 | 2.242x |
| textured 4bpp flat | 153.0 | 583.5 | 3.814x |
| textured 4bpp semi flat | 110.8 | 218.0 | 1.968x |
| textured 4bpp raw flat | 288.9 | 589.1 | 2.039x |
| textured 8bpp flat | 287.0 | 716.2 | 2.495x |
| textured 16bpp flat | 166.8 | 721.3 | 4.324x |
| gouraud | 358.4 | 1733.7 | 4.837x |
| untextured flat | 839.5 | 8795.8 | **10.477x** |
| untextured flat semi | 235.9 | 2788.7 | **11.822x** |
| untextured gouraud semi | 174.4 | 1117.5 | 6.408x |
| flat small | 340.0 | 715.8 | 2.105x |
| textured flat small | 113.3 | 219.7 | 1.939x |
| gouraud small | 204.3 | 253.2 | 1.239x |
| solid rect | 12443.5 | 20363.0 | 1.636x |

`tools/bench_raster_pairs.py` passes all floors: textured 4bpp 1.201x (floor
1.10), textured 8bpp 1.728x (1.10), textured 16bpp 2.247x (1.04), gouraud
4.878x (0.95), solid rect 1.625x (0.95).

Full-machine paired runs (3 alternating pairs, same workload):
- Crash Bandicoot 3,000 fields: raster median 859.3 ms -> 319.6 ms (2.69x);
  whole run 595.9 -> 665.6 fields/s (1.12x; non-raster CPU dominates).
- Symphony of the Night 1,500 fields: raster median 132.4 ms -> 29.3 ms
  (4.52x); whole run 751.9 -> 761.4 fields/s (within host noise).
- Final-frame PPMs are byte-identical to baseline for both games.

Correctness:
- Randomized old-vs-new differential fuzz: 90,101 primitives (triangles,
  quads, rects, all flags/tpage depths/windows/masks/tags/areas, overlapping
  VRAM feedback) matched bit-for-bit in VRAM and tag arrays.
- `slopstation_test_gpu --manifest roms/tests/gpu_tests.txt`: 19/19 pass.
- `ctest --test-dir out/build/x64-windows -R slopstation`: 22/22 pass.
- No new compiler warnings with MSVC `/W4`; changed file only
  `src/emulator/raster.cpp`.

## Risks / Trade-offs

- Extra SSE2 template code grows `raster.cpp`; compile time is a small fraction
  of the full build and only the bounded span policies are instantiated.
- 4bpp/8bpp Gouraud batches stay scalar to avoid regressions from sparse
  transparency and feedback replays; 16bpp uses guarded SIMD.
- The CLUT snapshot guard intentionally falls back on rare self-overwriting
  draws; correctness is prioritized over speed for those cases.
