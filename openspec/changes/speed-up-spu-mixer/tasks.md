# Tasks

## 1. Baseline and synthetic SPU gate

- [ ] 1.1 Add a `slopstation_bench --path spu` synthetic workload that exercises plain voices, modulation/noise/sweep, ADPCM filters, envelopes, and CDDA/XA, and record baseline rates and audio hash
- [ ] 1.2 Record baseline game profile SPU shares and existing SPU register/memory/audio test WAV hashes

## 2. Block frame driver

- [ ] 2.1 Implement a block-oriented frame driver used by `spu_step`/`spu_advance_frames`, hoisting plain-mode, main-volume, and CD-source state while preserving per-sample `stage` flushing and pending KON/KOF boundaries
- [ ] 2.2 Differential-test the block driver against the scalar sample tick for random voice states, modes, and frame counts; verify identical samples and state
- [ ] 2.3 Run `slopstation_test_spu` manifests and compare audio WAV hashes; verify no register/memory/IRQ changes

## 3. Envelope and ADPCM

- [ ] 3.1 Add cached envelope next-step/level spans with exact invalidation on ADSR/phase/level changes, falling back to the full tick when a threshold can be crossed
- [ ] 3.2 Extend SIMD filter-0 decode for all shifts and optimize scalar filter 1-4 block decode; verify random ADPCM blocks across filters/shifts produce byte-identical decoded samples
- [ ] 3.3 Verify SPU voice/audio tests and benchmark the envelope/ADPCM impact on `--path spu`

## 4. CD audio and SPU DMA bulk paths

- [ ] 4.1 Add a bulk CDDA/XA frame render interface with a fixed arena-owned staging buffer and no-playback fast path; differential-test CDDA/XA sectors, phase, reports, mute, and end-of-track against per-frame calls
- [ ] 4.2 Add contiguous SPU transfer read/write helpers and use them from `dma_run_spu` and FIFO drain while preserving 512 KiB wrap, byte order, mode gating, and tracing; verify DMA/SPU manifests
- [ ] 4.3 Verify audio WAV/game hashes remain identical through CDDA/XA playback and DMA transfers

## 5. Verification and evidence

- [ ] 5.1 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation` and SPU test manifests
- [ ] 5.2 Record paired `--path spu` and game/profile measurements; verify no regression on inactive-voice or host-clock paths
- [ ] 5.3 Record measured results and any rejected SIMD/layout experiments in `design.md`

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
