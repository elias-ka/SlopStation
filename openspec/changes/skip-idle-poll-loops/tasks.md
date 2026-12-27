# Tasks

- [x] 1. Add `BLOCK_FLAG_SPIN` and build-time candidate analysis in
  `block_cache.h` / `block_cache.cpp`.
- [x] 2. Add `bus_spin_read_pure` predicate in `bus.h` / `bus.cpp` with RAM,
  scratchpad, and safe status-register allowlist.
- [x] 3. Implement fixed-point snapshot and cycle fast-forward in
  `cpu_run_chained` and `cpu_run_prepared`.
- [x] 4. Make JIT spin-candidate blocks return to the prepared runner so the C
  fast-forward applies to JIT runs.
- [x] 5. Add a synthetic poll-loop test covering block, JIT, and precise paths
  and verify existing test suites.
