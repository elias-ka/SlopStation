# Tasks

## 1. Shared stub region and block entry

- [x] 1.1 In `src/emulator/jit_x64.cpp`, replace the per-block prologue/return/chain tail with a process-wide shared stub region containing `root_entry`, `return_entry`, and `chain_entry`; add `CachedBlock::jit_body_entry` in `src/emulator/block_cache.h`, initialize/clear it in `block_cache.cpp` and `cpu.cpp`, and publish it from `jit_compile`. Verify `slopstation_test.exe` passes.
- [x] 1.2 Verify the shared prologue selects `Bus::fastmem_base` or `Bus::ram`, the root trampoline preserves caller `r14`, and chained blocks reuse the root frame without changing guest state or cycles. Verify the JIT differential, fastmem, isolated-mode, chain, and interrupt tests pass.

## 2. Integration verification and benchmark

- [x] 2.1 Run the full build, `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`, and the PeterLemon CPU manifest.
- [x] 2.2 Run paired `slopstation_bench --path jit --jit on --fastmem on/off --cycles 32000000` runs for ALU and `LOADSTORE/LW`, record throughput and compile/patch counts, and compare against the pre-change numbers.
