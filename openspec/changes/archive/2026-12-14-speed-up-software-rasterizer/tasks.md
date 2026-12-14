# Tasks

## 1. Profile the rasterizer

- [x] 1.1 Instrument rasterizer primitives/spans/parameters on Crash and SotN; record scan share, textured rect share, dither/Gouraud share, and texture depths
- [x] 1.2 Identify the dominant costs: per-scanline coverage scans, per-row flat textured dispatch/modulation, and scalar Gouraud/alpha spans

## 2. Implement optimizations

- [x] 2.1 Replace per-scanline coverage scanning with an exact incremental edge walker preserving the top-left rule
- [x] 2.2 Add direct flat fills, local span-field loads, and by-reference `draw_span` without alias reloads
- [x] 2.3 Add flat texture palettes/shade LUTs/direct copy and preserve CLUT VRAM feedback
- [x] 2.4 Add axis-aligned plain textured-rectangle fast paths with contiguous byte/chunk sampling
- [x] 2.5 Vectorize untextured Gouraud/semi/dither and flat semi spans with SSE2
- [x] 2.6 Vectorize plain 16bpp Gouraud modulation with exact per-batch feedback detection/fallback

## 3. Verification and evidence

- [x] 3.1 Differential fuzz old vs new rasterizer over 90,101 random primitives; verify VRAM and tags bit-identical
- [x] 3.2 Run `slopstation_test_gpu --manifest roms/tests/gpu_tests.txt` (19/19) and `ctest -R slopstation` (22/22)
- [x] 3.3 Run 5 alternating paired raster benchmark runs; verify all spec floors pass and record medians in `design.md`
- [x] 3.4 Run paired full-machine game workloads and byte-identical PPM comparisons for Crash and SotN; record results in `design.md`
- [x] 3.5 Verify MSVC build has no new warnings; `git diff --check` clean

## Workflow follow-up

- Change archived as internal optimization (`skip_specs: true`); no guest-visible behavior change.
