# Tasks

## 1. Baseline and transfer/device coverage

- [ ] 1.1 Record baseline `slopstation_bench --path transfers`, `--path game` GPU/profile rates, and device access counts; add differential coverage for hot I/O region reads/writes
- [ ] 1.2 Add/verify tests for region ordering, locked ranges, partial-word writes, trace ordering, and bus faults through the new fast lookup path

## 2. Hot I/O dispatch LUT

- [ ] 2.1 Add an arena-owned 16-byte-granular lookup table for `0x1F801000..0x1F801FFF` populated from bus registration order, with fallback to `find_region` for non-hot addresses
- [ ] 2.2 Verify every hot device (interrupts, DMA, GPU, MDEC, timers, SIO0/1, SPU, CD-ROM) and locked gap has identical read/write behavior with and without the LUT; run CPU/GPU/SPU/CD test suites

## 3. GPU and timer synchronization split

- [ ] 3.1 Track/cache `timers_need_gpu_edges` in `Machine` and split GPU-access advancement from timer advancement when timers do not consume GPU scanline edges
- [ ] 3.2 Verify timer hblank/VBlank gating, timer reads, GPU status/VBlank reads, and field/timer deadlines match combined advancement across mode combinations; run timers/machine/interrupt tests
- [ ] 3.3 Benchmark GPUSTAT/GPUREAD polling and direct GPU register access to confirm reduced per-access work

## 4. Direct GPU transfers and 24bpp display

- [ ] 4.1 Tighten direct CPU GP0 upload/readback paths (single-word and bulk) while preserving mask/tag/hold/wrap behavior; verify `--path transfers` checksum and differential upload/readback cases
- [ ] 4.2 Vectorize 24bpp display row conversion and verify bit-identical ARGB output against `display_pixel_24` across widths/offsets/wrap and `--path transfers` display checks
- [ ] 4.3 Verify GPU golden suite `slopstation_test_gpu --manifest roms/tests/gpu_tests.txt` and compare direct/bulk transfer benchmark rates

## 5. Bulk DMA device transfers

- [ ] 5.1 Add CD-ROM contiguous data-to-RAM copy chunks with boundary/underflow/sync-mode fallbacks and verify CD DMA/read tests
- [ ] 5.2 Add MDEC contiguous output/input word chunks and wire `dma_run_mdec` to them with wait/budget/trace fallbacks; verify MDEC/DMA tests
- [ ] 5.3 Use the shared SPU contiguous transfer helpers in `dma_run_spu` and verify SPU DMA/memory tests and 512 KiB wrap cases

## 6. Verification and evidence

- [ ] 6.1 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation` plus GPU/SPU/CD/DMA manifests
- [ ] 6.2 Record paired transfer/display/DMA benchmark results and verify no regression on hardware-pressure or traced paths
- [ ] 6.3 Document measured results and rejected variants in `design.md`

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
