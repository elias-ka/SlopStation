# Proposal

## Why

The JIT memory fast path handles Lwc2/Swc2 as ordinary RAM/BIOS accesses but
never checked `SR.CU2`. With COP2 disabled the shared instruction handler
raises the Coprocessor Unusable exception, while compiled code accessed memory
and GTE registers directly. The JaCzekanski CPU suite's `testSwc2Disabled`
fails under `--jit on` as a result.

## What Changes

- Emit the existing COP2 cold check before inline Lwc2/Swc2 accesses so a
  disabled CU2 branches to the shared helper cold exit and raises the exception.
- Add a CTest entry running the JaCzekanski CPU manifest with `--jit on` to
  keep the JIT conformance path covered.

## Capabilities

None; restores the existing documented Coprocessor Unusable behavior.

## Impact

- `src/emulator/jit_x64.cpp`, `src/CMakeLists.txt`
- `ps1_docs/cpu/cpuspecifications.md` (CU2 enable / Coprocessor Unusable)
