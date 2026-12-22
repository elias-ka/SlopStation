# Tasks

## 1. Baseline and raster benchmark coverage

- [ ] 1.1 Record baseline `slopstation_bench --path raster` rates and add cases for 4bpp/8bpp Gouraud textured spans, textured flat semi, small Gouraud/textured triangles, and textured small rectangles
- [ ] 1.2 Add/verify a scalar-vs-candidate differential harness covering flags, windows, dither, semi, mask, tag, and overlapping source/destination VRAM feedback cases

## 2. Per-primitive dispatch and state hoisting

- [ ] 2.1 Split triangle draw paths by texturing/Gouraud/flat mode, select writer dispatch once per primitive, and hoist `TextureInfo`/palette/LUT mode state out of the scanline loop
- [ ] 2.2 Move palette/shade stack buffers into specialized flat-textured helpers (or bounded scratch) and avoid unused per-triangle work; verify GPU golden suite `slopstation_test_gpu --manifest roms/tests/gpu_tests.txt` remains 19/19
- [ ] 2.3 Compare raster benchmark rates on short spans and verify no per-pixel output changes against the differential harness

## 3. Vectorized textured spans

- [ ] 3.1 Implement SSE2 4bpp/8bpp plain Gouraud textured spans with 8-pixel sampling, exact shading, transparency, window template handling, and per-batch destination-feedback replay
- [ ] 3.2 Implement SSE2 textured flat semi-transparent blending with per-lane alpha gating for all semi modes; keep scalar fallback for unsupported combinations
- [ ] 3.3 Evaluate and implement optimized palette-backed flat/rectangle sampling (branch hoisting, transparency fast paths; optional runtime-dispatched SSSE3/AVX2 gather only if baseline flags stay unchanged)
- [ ] 3.4 Differential-test vector paths against scalar reference with randomized triangles, flags, dither phases, and VRAM feedback; run GPU golden suite after each group

## 4. Setup and line arithmetic

- [ ] 4.1 Replace `setup_scan_edge` 64-bit floor-divmod with a proven 32-bit/exact fast path and add boundary tests for all edge orientations and clipped spans
- [ ] 4.2 Add an exact reciprocal/remainder division helper for triangle color and texture gradients, prove equality on reachable/random inputs, and retain the original fallback
- [ ] 4.3 Replace Gouraud line per-pixel divisions with an exact incremental DDA and verify line output against the scalar formula over positive/negative deltas

## 5. Verification and evidence

- [ ] 5.1 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation` plus the GPU manifest
- [ ] 5.2 Record paired raster benchmark improvements (4bpp/8bpp Gouraud, semi, small triangles, rectangles) and verify no regression on large fills/transfers
- [ ] 5.3 Run randomized differential comparisons for every new path and record measured results and rejected attempts in `design.md`

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
