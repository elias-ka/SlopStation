# Tasks

## 1. Restore the guest-VA window and bus surface

- [x] 1.1 In `src/emulator/machine.cpp`, restore the 4 GiB guest-VA window: map RAM views at KUSEG/KSEG0/KSEG1 offsets with 1 MiB views through the 2 MiB backing, map BIOS views at the three BIOS alias bases with 512 KiB views, keep `bus.ram = window->base`, `bus.bios = window->base + BUS_BIOS_BASE`, and keep the scratchpad in the arena rather than mapping it (`ps1_docs/system/memorymap.md`, `ps1_docs/system/memorycontrol.md`). Verify a machine has no window mapping at the scratchpad/KUSEG-hole/KSEG2 addresses and that RAM/BIOS aliases share backing.
- [x] 1.2 In `src/emulator/bus.h` and `bus.cpp`, remove the compact `BUS_BIOS_WINDOW_BASE`/`BUS_IO_WINDOW_BASE`/`BUS_WINDOW_SIZE` layout, update `bus_sync_window` to protect RAM and BIOS spans at all three alias bases, and update `bus_can_fastmem` to validate guest-VA window containment (rejecting scratchpad, I/O, holes, KSEG2, BIOS writes, and inactive mirrors). Verify with `cmake --build --preset x64-windows-rel` and the bus/window tests.
- [x] 1.3 In `src/tests/test_base.cpp`, restore guest-VA layout tests: RAM and BIOS mirror aliases at guest-VA offsets, coherence through window and bus, KUSEG hole/KSEG2/scratchpad/KSEG1-scratch/I/O/EXP faults, and RAM mirror shrink/expand plus BIOS mirror toggle protections. Verify with `./out/build/x64-windows/bin/slopstation_test.exe` and `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.

## 2. Simplify JIT fastmem and slow fallback

- [x] 2.1 In `src/emulator/jit_x64.cpp`, simplify the dynamic fastmem path in `emit_memory`: compute the guest VA in `edx`, keep the width alignment check, keep the five-byte patch slot, emit direct `[r12 + rdx]` loads/stores, remove segment/mask/mirror/BIOS/I/O classification and translation, and use a single `test edx, 1F000000h` branch for RAM `+6` versus BIOS `bios_cycles` load costs (`ps1_docs/system/memorymap.md`, `ps1_docs/cpu/cpuspecifications.md`). Verify fastmem-on JIT differential state/cycles match the block runner and single-step path for RAM and BIOS through all aliases.
- [x] 2.2 In `src/emulator/jit_x64.cpp`, simplify the static zero-base path to compile-time `bus_can_fastmem` direct access or direct checked slow call, and make `slow_pc` and missing-fault-handler cases emit the checked slow path directly instead of the software classification chain. Verify differential tests for fastmem on/off, `--fastmem off`, and no-window fallback.
- [x] 2.3 Verify and extend `src/tests/test_base.cpp` for the 4 GiB window fault handler: first I/O fault, first scratchpad fault, BIOS write discard, misaligned access exception, unmapped/KSEG2 bus error, and single application of a faulting store; verify patched callsites converge and mapping changes clear slow marks. Run `slopstation_test.exe` and the PeterLemon CPU regression manifest (`./out/build/x64-windows/bin/slopstation_test_peterlemon --manifest roms/tests/peterlemon_cpu_tests.txt` when present).

## 3. Handle isolated cache mode at runner and block boundaries

- [x] 3.1 In `src/emulator/cpu.cpp`, gate scheduled execution to the single-step checked path when `COP0 SR.IsC` is set, and mark blocks that can write COP0 `SR` or execute `RFE` (including the block-builder flag needed in `src/emulator/block_cache.cpp`/`jit_x64.cpp`) so they return to the runner instead of chaining. Verify an isolated-mode block transition matches the checked icache behavior on entry and exit, including values and cycles.
- [x] 3.2 Remove the per-access `cop0[SR]` loads/tests from the static, dynamic, and no-window memory paths in `src/emulator/jit_x64.cpp` now that runner gating covers isolated mode. Verify the isolated-cache tests from 3.1 and normal fastmem-on/off differential tests pass, and confirm normal cached-mode cycle totals are unchanged.

## 4. Integration verification and measurement

- [x] 4.1 Run the full build and suites in both fastmem modes: `cmake --build --preset x64-windows-rel`, `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`, the PeterLemon CPU manifest, and the JaCzekanski CPU, GPU golden, and SPU suites when their BIOS/ROM assets are present; confirm which suites were actually registered. Verify no regressions with fastmem on or off.
- [x] 4.2 Run paired benchmark comparisons with `slopstation_bench` on the documented ALU and `LOADSTORE/LW` workloads (`--path jit --jit on --fastmem on` versus `--fastmem off`, `--cycles 32000000`), record throughput and patch counts, and confirm fastmem on is not slower and improves memory-using workloads without changing guest state or cycles.

## Workflow follow-up

- Archive the change after review and the full verification above pass.
