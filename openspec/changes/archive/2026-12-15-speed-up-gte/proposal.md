# Proposal

## Why

GTE command execution still paid the old per-term 44-bit wrap/branch cost on
every matrix multiply and clamp, NCDT/NCCD/NCT triple lighting commands repeated
that work three times, and the JIT treated every COP2 instruction as a cold
helper call. A synthetic GTE-only JIT workload ran at ~80 Mcycles/s when
streaming COP2 register moves, and the GTE command microbenchmark showed 35-180
ns per command.

## What Changes

- Add constexpr GTE flag/range constants, branchless clamp/sign handling, a
  fast in-range `check_mac` path, packed color-FIFO writes, and a direct primary
  color multiply path.
- Add bounded fast paths for RTPS and RTPT: RTPS skips per-term wrap checks when
  the full transform fits in 44 bits; RTPT vectorizes the three vertices with
  SSE2 when every intermediate fits in 32 bits, otherwise falling back to the
  exact scalar path.
- Inline COP2 data/control register moves, GTE commands, and LWC2/SWC2 memory
  operations in the x64 JIT, preserving CU2 exception cold exits, load delay,
  isolated accesses, fault patching, and GTE command latency.
- Add `slopstation_bench --path gte` and `tools/bench_gte_pairs.py`.

Internal optimization, no guest-visible GTE register, flag, color, coordinate,
or timing change (`skip_specs: true`).

## Capabilities

### New Capabilities

- None.

### Modified Capabilities

- None. GTE arithmetic, latency, COP2 load delay, and bus behavior are
  unchanged.

## Impact

- `src/emulator/gte.cpp`, `src/emulator/jit_x64.cpp`,
  `src/tools/benchmark.cpp`, `tools/bench_gte_pairs.py`.
- Verification: randomized differential old-vs-new command fuzzing,
  `gte-test-all` on precise and JIT paths, full ctest 22/22, paired
  `--path gte` microbenchmark, and synthetic GTE PS-EXE JIT workloads.
