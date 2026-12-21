# Tasks

## 1. Implement

- [x] 1.1 Remove the duplicate frontend conversion buffer, convert directly into the published frame under the mutex, and use a single contiguous texture upload copy when the pitch is packed.
- [x] 1.2 Track audio queue depth from one query per push/trim in `frontend_sdl.cpp`.
- [x] 1.3 Replace per-64 KiB page slot LUTs with recycled 4 KiB chunk LUTs and a compact cacheable-chunk lookup table; regenerate `debug_state_schema.inc`.
- [x] 1.4 Append machine watch PCs without per-add hash rebuilds and build the hash once at machine creation.
- [x] 1.5 Update the `interrupts_update_cpu` comment.

## 2. Verification

- [x] 2.1 Build all targets with `cmake --build --preset x64-windows-rel`.
- [x] 2.2 Run `slopstation_test.exe` and `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`; all 22 tests pass.
