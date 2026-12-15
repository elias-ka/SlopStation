# Tasks

## 1. Deduplicate the dynamic fastmem slow path

- [x] 1.1 In `src/emulator/jit_x64.cpp`, make the dynamic fastmem load/store path use one out-of-line `JitStub::label` for both the alignment branch and the fault handler patch slot; remove the duplicate inline `emit_slow_memory` emission, keep the pre-access register-cache snapshot before load commit, and simplify the load cost path to fall through to commit. Verify `slopstation_test.exe` passes.
- [x] 1.2 Run the full build, `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`, and the PeterLemon CPU manifest.
- [x] 1.3 Run paired `slopstation_bench --path jit --jit on --fastmem on/off --cycles 32000000` runs for ALU and `LOADSTORE/LW`, record throughput and compile/patch counts, and compare with the previous numbers.
