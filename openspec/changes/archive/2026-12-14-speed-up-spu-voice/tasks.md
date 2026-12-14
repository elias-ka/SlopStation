# Tasks

## 1. Profile SPU execution

- [x] 1.1 Attribute full-machine SPU time on Crash and SotN and identify active-voice/sample-tick/ADPCM/mixing costs
- [x] 1.2 Identify the common plain voice configuration (pitch modulation, noise, sweeps idle) and filter-0 ADPCM share

## 2. Implement SPU voice optimizations

- [x] 2.1 Add pending/playing/sweep voice masks and skip inactive voices/key polling
- [x] 2.2 Cache effective envelope step/inc and latched base state between level changes
- [x] 2.3 Add plain fast path when modulation/noise/sweeps are idle
- [x] 2.4 Speed up ADPCM decode (nibble LUT, unrolled pairs, `mem_copy`, SSE2 filter 0) and mono-volume mixing
- [x] 2.5 Measure and reject slower SSE2 Gaussian/packed-history/branchless variants

## 3. Verification and evidence

- [x] 3.1 Paired SPU microbenchmark and game profile measurements show 1.3-1.4x SPU improvement
- [x] 3.2 Verify identical WAV SHA-256/game audio hashes and run SPU/ctest suites
- [x] 3.3 Integrate into main with combined regression tests and verify full 22/22 ctest suite

## Workflow follow-up

- Archived as internal optimization (`skip_specs: true`); no guest-visible behavior change.
