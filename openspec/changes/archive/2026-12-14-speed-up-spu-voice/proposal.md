# Proposal

## Why

`--path game --profile --stats` attributed 473 ms (11.0% of wall time) on
Crash Bandicoot 3,000 fields and 311 ms (17.3%) on Symphony of the Night
1,500 fields to SPU execution. The sample tick processed inactive voices,
recomputed envelope steps, took slow branches for inactive modulation/sweep
features, and decoded ADPCM nibbles and Gaussian samples with avoidable
per-sample overhead.

## What Changes

- Track pending/playing/sweep voices with masks so inactive voices and
  key-on/key-off polling are skipped.
- Cache effective envelope step/inc between envelope level changes and keep
  hot voice state compact.
- Add a plain voice fast path when pitch modulation, noise, and volume sweeps
  are idle.
- Speed up ADPCM decode with a nibble lookup table, unrolled pair loop,
  `mem_copy` block fetch, and an SSE2 filter-0 decoder.
- Share one multiply in mono-volume mixing when left/right volumes match.

Internal optimization, no guest-visible audio or timing change
(`skip_specs: true`).

## Capabilities

### New Capabilities

- None.

### Modified Capabilities

- None. Audio samples, SPU registers, memory transfers, IRQs, and timing are
  unchanged.

## Impact

- `src/emulator/spu.cpp`, `src/emulator/spu.h`.
- Verification: paired SPU microbenchmark, game `--profile` runs, identical
  WAV and game audio hashes, SPU register/memory/audio/host-clock tests, and
  the full registered ctest suite.
