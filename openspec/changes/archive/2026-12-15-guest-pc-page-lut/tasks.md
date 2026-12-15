# Tasks

## 1. Page-keyed block cache

- [x] 1.1 In `src/emulator/block_cache.h` and `block_cache.cpp`, add the 3-alias × 64 KiB page LUT, per-block page chain links, free-slot chain, and round-robin eviction cursor; replace the direct-mapped hash lookup with exact PC lookup in the page chain and preserve in-place rebuild and span retirement. Verify `slopstation_test.exe` passes.
- [x] 1.2 In `src/tests/test_base.cpp`, update the span-churn test for page-keyed residency and verify colliding-hash loop blocks stay compiled across repeated entries.
- [x] 1.3 Run `cmake --build --preset x64-windows-rel`, `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`, and the PeterLemon CPU manifest.
