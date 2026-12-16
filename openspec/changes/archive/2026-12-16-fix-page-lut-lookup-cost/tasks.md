# Tasks

## 1. Replace page chains with direct per-page slot LUTs

- [x] 1.1 In `src/emulator/block_cache.h`/`block_cache.cpp`, replace the per-page linked block chain with lazily allocated per-page `u16` direct slot arrays; keep arena-backed allocation, free-chain behavior, eviction slot clearing, in-place rebuild retention, and exact segment/page indexing. Verify `slopstation_test.exe` passes.
- [x] 1.2 Re-run the Crash Bandicoot headless game benchmark at 1200 fields with JIT/fastmem on and off, confirming the lookup regression is gone and JIT is faster than baseline.
- [x] 1.3 Run `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure` and the PeterLemon CPU manifest.
