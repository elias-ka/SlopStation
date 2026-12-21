# Tasks

## 1. Implement

- [x] 1.1 Add aligned fast RAM/BIOS load/store handling to the interpreter block-state path with cold fallback.
- [x] 1.2 Update RAM/BIOS mirror pages and costs incrementally and stop rebuilding page tables on device registration.
- [x] 1.3 Resolve the CPU fetch page once and streamline the interrupt predicate check.
- [x] 1.4 Grow JIT span/site/slow-PC registries lazily from the arena.
- [x] 1.5 Share GTE register access descriptors between the interpreter and JIT emitters and remove the duplicate cached-op executor.

## 2. Verification

- [x] 2.1 Build all targets with `cmake --build --preset x64-windows-rel`.
- [x] 2.2 Run `slopstation_test.exe` and `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`; all 22 tests pass including the JaCzekanski GTE register/opcode suite.
- [x] 2.3 Verify `tools/gen_debug_state.py --check` reports the generated schema up to date.
- [x] 2.4 Benchmark smoke runs for scheduled, precise, and JIT paths complete.
