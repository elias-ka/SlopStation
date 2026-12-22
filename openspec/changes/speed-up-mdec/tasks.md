# Tasks

## 1. Baseline and MDEC differential harness

- [ ] 1.1 Add a synthetic `slopstation_bench --path mdec` workload or decode timing case using representative compressed macroblocks and record baseline throughput/checksum
- [ ] 1.2 Add a scalar-vs-candidate differential harness for `rl_decode_block`, `idct_fast`/`idct`, and `compose_macroblock` covering random/extreme coefficients, all output depths/modes, signed/unsigned, bit15, and output-capacity boundaries

## 2. YUV compose optimization

- [ ] 2.1 Hoist shared 2x2 chroma work and implement exact SSE2 compose for 24bpp/15bpp output with scalar fallback; verify byte-for-byte identical output on random macroblocks and all depth/mode flags
- [ ] 2.2 Benchmark compose on the synthetic workload and verify no changes to `output_bytes` bounds, status, or decode cursor

## 3. IDCT optimization

- [ ] 3.1 Implement exact SSE2 standard-scale `idct_fast` with 64-bit-safe arithmetic and final shift/clamp matching scalar; verify pixel equality on random extremes, DC-only, and saturation cases
- [ ] 3.2 Measure custom-scale `idct` and optimize/unroll only if exact and worthwhile; otherwise keep scalar and document the decision

## 4. RL decode optimization

- [ ] 4.1 Optimize `rl_decode_block` block zeroing, hoisted scale/quant state, cursor bounds, exact division/clamp sequences while preserving padding, escape, partial-stream, and finalization behavior
- [ ] 4.2 Differential-test truncated and malformed streams, `0xFE00` padding, `q_scale==0`, standard/non-standard scale, and single/dense coefficient blocks against the scalar path

## 5. Verification and evidence

- [ ] 5.1 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation`, MDEC/DMA/GPU tests and any existing MDEC ROM manifests
- [ ] 5.2 Record paired `--path mdec` throughput, MDEC-heavy game/FMV profile results, and output checksum equality; record rejected variants in `design.md`

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
