# Proposal

## Why

Full-machine profiling attributed 25-28% of execution time to the scheduler in
game runs and ~40% of the JIT-off scheduled path on the ALU benchmark. There is
no 10x change in this subsystem: the tier is a fraction of total runtime, and on
tiny-block workloads a large part of the reported scheduler share is the
`--stats` timing instrumentation itself (one `rdtsc` per block/step in the
scheduler bucket), not avoidable emulator work. The remaining overhead was still
real and measurable:

- the observation-PC check scanned the whole watch list (11 PCs in every
  machine, including the ALU benchmark and game runs) on every block and every
  single-step instruction in a scheduled run;
- every block entry recomputed the SR/CAUSE interrupt predicate;
- every block entry called `code_cache_lookup` and every block round-tripped the
  64-byte `BlockState` through `Cpu` (`block_state_load`/`block_state_store`),
  which dominates blocks that average two ops.

The archived `2026-12-08-speed-up-block-local-ops` change observed the same
2-op average block shape (the ALU workload's hot loop is a two-instruction
self-branch) and the earlier template change rejected localizing the memory
path. Neither addressed scheduler dispatch or the per-block state round-trip.

## What Changes

- Build an open-addressed watch-PC hash once per machine (`machine_add_watch_pc`)
  and pass it in `CpuWatch`; scheduled loops use O(1) probes instead of the
  linear scan. Lists that do not supply a hash keep the linear scan.
- Cache the block-entry interrupt predicate in `Cpu::irq_pending`, refreshed on
  reset, `mtc0 SR`, `mtc0 CAUSE`, `rfe`, exception entry, and run entry.
- Remember each block's last interpreter successor (`CachedBlock::chain_block`)
  and validate it against the PC, generations, count, and trace mode before
  bypassing `code_cache_lookup` and the fetch-eligibility check.
- Add an interpreter-only chained runner (`cpu_run_chained`) for the JIT-off,
  unprofiled path. It keeps `BlockState` resident across consecutive cacheable
  blocks and synchronizes `Cpu` only before single-step instructions, interrupt
  checks, watch stops, cold ops, device boundaries, and returns. The public
  block runner shares the extracted `block_run_ops` body so both paths keep
  identical architectural semantics.
- Keep the JIT, paranoid, and stats paths on the existing loop (with the watch
  hash, interrupt predicate gate, and successor prediction).

Internal optimization, no guest-visible behavior change (`skip_specs: true`).

## Capabilities

### New Capabilities

- None.

### Modified Capabilities

- None. Guest registers, memory, cycles, exceptions, watch stops, device
  boundaries, and rendered frames are unchanged.

## Impact

- `src/emulator/cpu.h`, `src/emulator/cpu.cpp`: watch hash type/helper, cached
  interrupt predicate, extracted block-op runner, chained interpreter loop.
- `src/emulator/block_cache.h`, `src/emulator/block_cache.cpp`: interpreter
  successor link on `CachedBlock` (reordered into existing padding, size stays
  448 bytes) and build reset.
- `src/emulator/machine.h`, `src/emulator/machine.cpp`: per-machine watch hash
  built as watch PCs are added and passed to `machine_run`.
- Verification: paired ALU benchmarks (`--path all`, `scheduled`, `nocache`,
  `jit`), paired Crash/SotN game runs with JIT off and on, byte-identical PPM
  and exact-cycle comparisons, PeterLemon 29/29, GPU 19/19, ctest 17/17, base
  test suite.
