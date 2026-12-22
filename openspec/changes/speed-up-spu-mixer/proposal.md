# Proposal

## Why

The SPU sample tick runs at 44.1 kHz and processes every active voice through
envelope, pitch, Gaussian interpolation, and mixing in scalar code
(`spu_sample_tick`, `voice_tick`, `gauss_interpolate` in `src/emulator/spu.cpp`).
The archived voice optimization improved SPU cost to roughly 10-17% of game
wall time (depending on workload), and the remaining per-sample loop still pays
per-frame function work, scalar filter 1-4 ADPCM decode, per-sample CD audio
callback checks, and word-at-a-time SPU DMA transfers. In `SpuClock::Cycle`,
`spu_step` invokes the sample tick one frame at a time; in `Host` mode
`machine_audio_sync` batches frames but still enters the same per-sample mixing
loop.

This is the largest non-CPU, non-rasterizer subsystem cost in the emulator. The
archived SPU change already rejected naive per-voice SSE2 Gaussian
(`pmaddwd`) and cross-voice AVX2 gather/transpose as slower without a layout
change, so this change targets block-level processing and callback/transfer
work first, with layout/SIMD work gated on measured microbenchmarks.

## What Changes

- Add block-oriented SPU frame generation (process multiple 44.1 kHz frames per
  call) for the plain and mixed voice paths, hoisting loop-invariant state and
  avoiding per-sample function/dispatch overhead while keeping every sample value
  identical.
- Reduce envelope per-sample overhead by detecting spans where the envelope
  counter cannot cross its step threshold or its level is unchanged, and by
  skipping inactive/pending masks without touching voice state.
- Extend SIMD ADPCM decode coverage (filter-0 all shifts/shift handling and
  fast scalar/unrolled paths for filters 1-4) and optimize nibble/block fetch
  state; keep exact adaptive filter arithmetic and saturation.
- Add bulk CD audio/XA frame rendering so the SPU pulls multiple frames at once
  instead of calling `cdrom_cdda_frame` per sample (including a no-playback fast
  path), and avoid the callback branch when no CD source is active.
- Add contiguous SPU RAM transfer helpers and use them from SPU DMA transfers
  for aligned, non-wrapping chunks while preserving the 512 KiB wrap and byte
  order.
- Add a synthetic SPU benchmark path/measurement and audio-exactness regression
  coverage.

Explicitly out of scope: reverb/capture buffer emulation, changed sample values
or ADPCM coefficients, SPU timing/IRQ/KON-grid changes, host audio resampling
or SDL device work, and a full cross-voice AVX2 refactor unless a paired
microbenchmark proves a win without changing the baseline compiler flags.

Affected subsystem: SPU (`src/emulator/spu.cpp`, `src/emulator/spu.h`),
CD audio pull (`src/emulator/cdrom.cpp` interface), SPU DMA loop
(`src/emulator/dma.cpp`), and the benchmark/tests.

Hardware references: `ps1_docs/spu/soundprocessingunitspu.md` (ADSR, pitch,
Gaussian interpolation, voice mix, noise), `ps1_docs/cdr/cdromformat.md` (ADPCM
sample format, XA rate), and `ps1_docs/cdr/cdromdrive.md` (CDDA/XA audio
delivery).

## Capabilities

### New Capabilities

- None. This is an internal SPU performance change with no guest-visible audio,
  register, memory, or timing change; `.openspec.yaml` sets `skip_specs: true`.

### Modified Capabilities

- None.

## Impact

- `src/emulator/spu.cpp`, `src/emulator/spu.h`: block sample loop, ADPCM
  decode, envelope/mix specialization, SPU transfer bulk helpers.
- `src/emulator/cdrom.cpp`: bulk CDDA/XA frame render interface and no-audio
  fast path.
- `src/emulator/dma.cpp`: SPU DMA uses chunk transfer helpers.
- `src/tools/benchmark.cpp`: optional `--path spu` synthetic measurement.
- Tests: SPU register/memory/audio ROM manifests and audio hash checks.
