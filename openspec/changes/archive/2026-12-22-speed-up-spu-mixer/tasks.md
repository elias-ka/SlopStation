# Tasks

## 1. Baseline and synthetic SPU gate

- [x] 1.1 Add a `slopstation_bench --path spu` synthetic workload that exercises plain voices, modulation/noise/sweep, ADPCM filters, envelopes, and CDDA/XA, and record baseline rates and audio hash (plain/mixed/cd hashes `6df9492791145cbb`, `60127b1db386342f`, `bd9dc7a73ab059b7`)
- [x] 1.2 Record baseline game profile SPU shares and existing SPU register/memory/audio test WAV hashes (Crash 600-field profile ~21% SPU; cycle/host SPU audio SHA-256 hashes recorded in `design.md`)

## 2. Block frame driver

- [x] 2.1 Implement a block-oriented frame driver used by `spu_step`/`spu_advance_frames`, hoisting plain-mode, main-volume, and CD-source state while preserving per-sample `stage` flushing and pending KON/KOF boundaries (single-sample cycle steps keep the scalar tick)
- [x] 2.2 Differential-test the block driver against the scalar sample tick for random voice states, modes, and frame counts; verify identical samples and state (`test_spu_block_differential`)
- [x] 2.3 Run `slopstation_test_spu` manifests and compare audio WAV hashes; verify no register/memory/IRQ changes (all six WAV hashes unchanged)

## 3. Envelope and ADPCM

- [x] 3.1 Add cached envelope next-step/level spans with exact invalidation on ADSR/phase/level changes, falling back to the full tick when a threshold can be crossed (evaluated per-chunk scheduled spans; rejected because scheduling overhead regressed the synthetic benchmark; kept exact extracted step path and simple counter tick)
- [x] 3.2 Extend SIMD filter-0 decode for all shifts and optimize scalar filter 1-4 block decode; verify random ADPCM blocks across filters/shifts produce byte-identical decoded samples (filter-0 SSE2 covers shifts 0-15; scalar loop unrolled 4 samples/iteration; differential test covers all filters/shifts)
- [x] 3.3 Verify SPU voice/audio tests and benchmark the envelope/ADPCM impact on `--path spu` (hashes unchanged; paired medians recorded in `design.md`)

## 4. CD audio and SPU DMA bulk paths

- [x] 4.1 Add a bulk CDDA/XA frame render interface with a fixed arena-owned staging buffer and no-playback fast path; differential-test CDDA/XA sectors, phase, reports, mute, and end-of-track against per-frame calls (`cdrom_cdda_render` + `test_cdrom_cdda_render`; `SpuCdSource::frame_block` in block driver)
- [x] 4.2 Add contiguous SPU transfer read/write helpers and use them from `dma_run_spu` and FIFO drain while preserving 512 KiB wrap, byte order, mode gating, and tracing; verify DMA/SPU manifests (`spu_transfer_read_words`/`write_words`, `test_spu_transfer_bulk`)
- [x] 4.3 Verify audio WAV/game hashes remain identical through CDDA/XA playback and DMA transfers (all SPU audio and CD tests pass)

## 5. Verification and evidence

- [x] 5.1 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation` and SPU test manifests (23/23 passed, GPU manifest 19/19)
- [x] 5.2 Record paired `--path spu` and game/profile measurements; verify no regression on inactive-voice or host-clock paths (paired medians: plain 1.05x, mixed 1.04x, cd ~1.00x; game profile SPU share unchanged)
- [x] 5.3 Record measured results and any rejected SIMD/layout experiments in `design.md`

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
