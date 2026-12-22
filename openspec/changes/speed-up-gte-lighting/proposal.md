# Proposal

## Why

The GTE has SSE2 fast paths for `RTPS` and `RTPT`, but the three-vector lighting
commands (`NCT`, `NCDT`, `NCCT`), single-vector lighting commands (`NCS`, `NCDS`,
`NCCS`, `CC`), color-matrix operations, and `MVMVA` remain scalar loops that
call `check_mac`, `clamp_ir`, and `clamp_sxy` per component. The current
`slopstation_bench --path gte` benchmark reports NCDT at ~9.6 Mcommands/s and
NCCT at ~12.2 Mcommands/s, with the mixed game workload at ~18.3 Mcommands/s.
PS1 3D games execute these commands per vertex; even a modest per-frame GTE
count multiplied by this rate is a meaningful game-side cost.

## What Changes

- Add bounded SSE2 fast paths for the three-vector lighting and color commands
  (`NCT`, `NCDT`, `NCCT`, and the lighting/matrix stages shared by `NCS`/`NCDS`/
  `NCCS`/`NCCS`), processing the three vectors in parallel when a conservative
  bound proves every matrix/color intermediate fits and cannot set a 44-bit MAC
  overflow flag; otherwise fall back to the exact scalar path.
- Vectorize the shared light-matrix and color-matrix stages with exact
  SIMD saturation/clamping and per-lane saturation flag accumulation, preserving
  MAC/IR/color FIFO/SZ/SXY update order and values.
- Add bounded fast paths for `MVMVA` and the primary/depth-cue stages where
  measured profiling shows a worthwhile gain, keeping the reserved matrix/far-
  color hardware quirks on the scalar path.
- Extend the GTE synthetic benchmark and add randomized scalar-vs-vector
  differential tests covering overflow/saturation flags, `sf`, `lm`, matrix and
  color matrix modes, far color, and all command variants.

Explicitly out of scope: changing GTE register layout, command latency,
saturation/flag semantics, division/UNR behavior, or adding new coprocessor
behavior; changing the JIT's COP2 register/transfer emission beyond calling the
faster GTE command entry points; CPU instruction work (separate change).

Affected subsystem: GTE (`src/emulator/gte.cpp`, `src/emulator/gte.h`) and the
GTE benchmark/tests.

Hardware references: `ps1_docs/cpu/gte/geometrytransformationenginegte.md`
(command list, MAC/IR saturation flags, light/color matrix math, UNR division,
SF/LM/matrix/vector selects, far-color hardware behavior).

## Capabilities

### New Capabilities

- None. This is an internal GTE performance change with no guest-visible
  register/flag/timing change; `.openspec.yaml` sets `skip_specs: true`.

### Modified Capabilities

- None.

## Impact

- `src/emulator/gte.cpp`: vectorized lighting/color-matrix helpers, fast-path
  dispatch and bounds analysis, shared scalar reference helpers.
- `src/emulator/gte.h`: only if command helpers or internal shared declarations
  change; external register/command API stays stable.
- `src/tools/benchmark.cpp`: additional GTE command cases/checksums.
- Tests: randomized GTE differential coverage and existing CPU/GPU/GTE test
  suites.
