# Tasks

## 1. Reuse assembler scratch state

- [x] 1.1 In `src/emulator/jit_x64.cpp`, replace the per-compile local `asmjit::CodeHolder`/`x86::Assembler` with a reusable thread-local scratch holder initialized once and reset with `CodeHolder::reinit()` per block while retaining the existing emit/finalize/flatten/relocate/copy pipeline. Verify `slopstation_test.exe` passes and record `slopstation_bench --path jit --jit on --fastmem on` compile/patch counts and throughput.

## 2. Selective code-generation invalidation

- [x] 2.1 In `src/emulator/cpu.cpp`, change the non-mapping code-generation invalidation path to retire and clear only compiled blocks whose words changed, leaving unchanged blocks' `jit_entry`, `jit_chain_entry`, `jit_span_rx`, state, and patched callsites intact; keep the full clear/flush for mapping changes. Verify with `slopstation_test.exe`.
- [x] 2.2 In `src/tests/test_base.cpp`, add coverage that after a code-generation change with two compiled blocks and a changed word in only one, the unchanged block keeps its compiled entry and patched fastmem callsite while the changed block is retired and recompiled. Verify with `slopstation_test.exe`.

## 3. On-demand successor compilation and chain interrupt boundary

- [x] 3.1 Extract/share the first-entry compile helper so the scheduled runner and `cpu_jit_chain` both compile eligible `JitState::None` blocks and update `jit_entry`, `jit_chain_entry`, and `jit_state` consistently.
- [x] 3.2 In `src/emulator/jit_x64.cpp`, make `cpu_jit_chain` refuse chaining when `cpu->irq_pending != 0`, compile an eligible uncompiled successor through the shared helper, and return its chain entry when available (low-RAM blocks still return to the runner). Emit the `Cpu::irq_pending` check in the generated block-end path before the inline predicted-successor fast path. Verify with `slopstation_test.exe`.
- [x] 3.3 In `src/tests/test_base.cpp`, add coverage for chained execution reaching an uncompiled eligible successor without a runner round trip and for a pending interrupt returning to the runner before the successor executes.

## 4. Integration verification and benchmark

- [x] 4.1 Run the full build, `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`, and the PeterLemon CPU manifest with the final state.
- [x] 4.2 Run paired `slopstation_bench --path jit --jit on --fastmem on/off --cycles 32000000` runs for ALU and `LOADSTORE/LW`, record throughput and compile/patch counts, and compare against the pre-change numbers.
