# Design

## Context

`src/emulator/gte.cpp` implemented each command with generic 44-bit wrap checks
after every multiply-add term, branchy saturation helpers, and three sequential
scalar vertex passes for RTPT/triple lighting commands. `src/emulator/jit_x64.cpp`
sent every COP2 move and GTE command through `cpu_jit_step_op`; a GTE register
stream therefore spent most of its time in helper-call bookkeeping rather than
in GTE work.

## Decisions

- **Constexpr GTE constants and cheap in-range checks:** define flag/range
  constants as `constexpr`, replace `sign_extend_44` with an arithmetic shift
  pair, and make `check_mac` test the 44-bit range once and only wrap/flag on the
  unlikely out-of-range path.
- **Clamps and color FIFO:** clamp helpers use min/max selects with a single
  mispredict-free saturation path; color FIFO construction writes one packed
  word instead of four bitfield read-modify-writes; primary RGB scaling always
  fits 44 bits and skips MAC range checks.
- **RTPS/RTPT bounded fast paths:** compute an absolute-value bound over the
  matrix, vertices, and translation first. If the full transform fits, RTPS
  skips per-term wrap checks. If every intermediate fits in signed 32 bits,
  RTPT computes all three vertices in one SSE2 vector (`pmaddwd` for pairs plus
  the third product, SIMD clamp/flag detection, scalar UNR divides and SXY
  products). Any bound failure falls back to the exact scalar path.
- **JIT COP2 inlining:** emit direct field loads/stores for MFC2/CFC2/MTC2/CTC2,
  inline LWC2/SWC2 through the existing direct-memory/fault-patch machinery,
  and call `gte_execute` directly with a compile-time command latency. Keep a
  cold exit that runs the shared helper to raise CU2 exceptions; keep COP2 load
  delay, isolated-mode checks, and bus fault stubs intact.
- **Benchmark:** `--path gte` drives the public GTE entry points over typical
  command cases and a game-like mix; the paired script alternates builds.

## Measured Result

Paired alternating `--path gte` runs (five-pair medians, Mcommands/s):

| Case | Baseline | Candidate | Ratio |
| --- | ---: | ---: | ---: |
| RTPS | 31.1 | 48.9 | 1.57x |
| RTPT | 11.0 | 21.6 | 1.96x |
| MVMVA | 38.2 | 56.4 | 1.48x |
| NCS | 30.1 | 43.7 | 1.45x |
| NCDS | 18.1 | 28.7 | 1.59x |
| NCDT | 6.2 | 10.2 | 1.65x |
| NCCT | 8.2 | 13.3 | 1.62x |
| game mix | 12.7 | 20.8 | 1.64x |

Checksum identical: `02df01c72aa66600`.

Synthetic GTE PS-EXE JIT loops (three-run medians, Mcycles/s):

| Workload | Baseline | Candidate | Ratio |
| --- | ---: | ---: | ---: |
| COP2 register stream | 80.7 | 1109.3 | 13.75x |
| RTPT + register mix | 184.3 | 584.6 | 3.17x |
| RTPT only | 192.0 | 480.4 | 2.50x |
| NCDT only | 191.9 | 456.2 | 2.38x |

The ~13.8x result is the JIT's GTE register/instruction dispatch path; command
arithmetic (RTPT/triple lighting) improves ~1.6-2.0x with exact fallback paths.

## Correctness

- 3,000,000 randomized commands and register states, old vs new full GTE state:
  0 mismatches; 2,000,000 RTPT-focused cases: 0 mismatches.
- `slopstation_test_cpu --bios roms/SCPH1001.BIN --manifest roms/tests/cpu_tests.txt gte-test-all` and `--jit on`: PASS.
- `ctest --test-dir out/build/x64-windows -R slopstation`: 22/22 pass.

## Risks / Trade-offs

- Bound checks add a handful of scalar operations per command; fallback paths
  preserve exact 44-bit wrapping for large/extreme inputs.
- JIT COP2 cold exits still use the interpreter helper for disabled CU2;
  register and command hot paths keep their existing timing and bus semantics.
