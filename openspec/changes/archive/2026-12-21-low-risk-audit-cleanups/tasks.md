# Tasks

## 1. Implement low-risk audit cleanups

- [x] 1.1 Replace the `gpu_next_vblank_cycles` scanline loop with O(1) edge distance computation in `src/emulator/gpu.cpp`; extend `test_gpu_deadlines` with wrapped, Y2=0, always-VBlank, mid-field, and late-field cases.
- [x] 1.2 Factor BIOS cost mapping into `bus_map_bios_costs` and use it from `bus_set_bios_cycles`; extend `test_bus_cycles` to check unchanged RAM/I/O costs and BIOS mirror pages.
- [x] 1.3 Gate the SPU noise LFSR update on `noise_mask` and bind `spu.cd_source` only when the configured disc is present.
- [x] 1.4 Remove redundant startup zeroing in `bus_init`, `code_cache_init`, and `machine_create` using `push_array_no_zero` with explicit initialization.
- [x] 1.5 Correct the `MACHINE_DEVICE_BATCH_CYCLES` comment in `src/emulator/machine.h`.
- [x] 1.6 Add `DebugBuffer` identity to debug region entries and route buffer reads/writes through `debug_state_region_buffer` in `debug_state.cpp` and `debug_server.cpp`.

## 2. Verification

- [x] 2.1 Build all targets with `cmake --build --preset x64-windows-rel`.
- [x] 2.2 Run `slopstation_test.exe` and `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`; all 22 tests pass including CPU, GPU, and SPU suites.
