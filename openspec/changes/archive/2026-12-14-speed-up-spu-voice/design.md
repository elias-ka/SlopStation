# Design

## Context

Headless gameplay spends 11-17% of wall time in the SPU sample/voice loop.
The common path runs many silent or inactive voices and plays ADPCM blocks
with filter 0, while most voices have pitch modulation, noise, and volume
sweeps idle.

## Decisions

- **Voice masks:** maintain pending/playing/sweep bitmasks so the sample tick
  and key-on/key-off checks iterate only active voices.
- **Cached envelope state:** effective envelope step/inc live in `SpuVoice`;
  latched base values are kept in a small hot-side array and refreshed only
  when the envelope level changes.
- **Plain fast path:** when pitch modulation, noise, and sweeps are idle, use
  the simpler loop; this is the profile-observed common case for the measured
  Crash/SotN windows.
- **ADPCM decode:** nibble lookup table, unrolled pair loop, `mem_copy` block
  fetch, and SSE2 filter-0 decoder (filter-0 blocks are ~45% Crash / ~88%
  SotN).
- **Mono mix:** share one multiply when `volume_left == volume_right`.

## Rejected Alternatives

- SSE2 per-voice Gaussian interpolation via `pmaddwd` with zero-padded
  coefficient rows: ~15% slower in the microbenchmark (`0.78 -> 0.90 s`), not
  landed.
- Packed 64-bit history and branchless pitch advance: both slower
  (`~0.80-0.82 s` vs `0.78 s`), not landed.
- Cross-voice AVX2 gather/transpose: no clean win given per-voice 188-byte
  state and sequential ADPCM/phase branches; baseline x64 flags stay
  unchanged.

## Measured Result

Paired alternating runs (host shared with other work; CPU-time medians):
- SPU synthetic microbenchmark, 4.8M frames / 12 active voices:
  **4.40 -> 6.16 Mframes/s (1.40x)**; uncontended pairs 5.08->7.01 and
  5.04->7.02 (~1.38-1.39x).
- Crash 3,000 fields `--profile`: SPU **476 -> 361 ms** and **475 -> 372 ms**
  (~1.28-1.32x); overall wall 4.284 -> 4.070 s (~1.05x).
- SotN 1,500 fields `--profile`: SPU **318 -> 273 ms** and **320 -> 245 ms**
  (~1.17-1.31x); overall wall 1.722 -> 1.636 s (~1.05x).

Exactness:
- SPU audio ROM WAV SHA-256 identical baseline vs candidate:
  `PlayADPCMSample` `7b2019...`, `PlaySong` `1eebeac...`, `Stereo`
  `52f754...`.
- Game audio hashes identical over full runs: Crash
  `0ec9a264cff0eabb` (2,211,500 frames), SotN `f465b8d9e0d4861c`
  (1,105,451 frames); microbenchmark hash identical `ed9beee1b5cdce6b`.
- SPU register/memory ROMs 3/3, audio cycle clock 3/3, host clock 3/3;
  registered ctest 17/17 in the isolated worktree and 22/22 in the merged
  parent tree.

## Risks / Trade-offs

- The fast-path/mask state is kept in sync on key-on, key-off, sweep, and
  envelope events; differential audio hashes cover the measured workloads.
- Further SPU gains need voice-major batching or cross-voice SIMD, with higher
  exactness/timing risk.
