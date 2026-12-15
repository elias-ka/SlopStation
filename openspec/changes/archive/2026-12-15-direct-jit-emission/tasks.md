# Tasks

## 1. Direct persistent encoder

- [x] 1.1 Add `src/emulator/jit_encoder.h` with the supported x86-64 forms, label/fixup resolution, reusable byte buffer, and memory/REX/SIB encoding; verify all encoder methods compile and the existing JIT differential tests pass.
- [x] 1.2 Replace the block `CodeHolder`/`Assembler` compilation pipeline in `src/emulator/jit_x64.cpp` with the direct encoder, migrate shared stub emission to it, copy finalized bytes into executable spans, and remove flatten/relocate/copy from the block path. Verify `slopstation_test.exe` passes.

## 2. Direct guest-word decoding

- [x] 2.1 Add `code_cache_decode_jit_ops` in `src/emulator/block_cache.h`/`block_cache.cpp` to decode raw block words into a compiler-local op buffer reconstructing delay-slot, side-exit, and load-mode metadata; update `emit_block` to consume the local ops with the original block pointer retained for generated metadata. Verify `slopstation_test.exe` passes without debug instrumentation.

## 3. Verification and benchmark

- [x] 3.1 Run `cmake --build --preset x64-windows-rel`, `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`, and the PeterLemon CPU manifest.
- [x] 3.2 Run paired `slopstation_bench --path jit --jit on --fastmem on/off --cycles 32000000` runs for ALU and `LOADSTORE/LW`, record throughput and compile/patch counts, and confirm generated-code behavior matches the previous conversion state.
