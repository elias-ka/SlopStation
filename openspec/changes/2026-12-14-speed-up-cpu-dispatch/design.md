# Design

## Context

`cpu_run_until` schedules cached blocks and single-step instructions between
device deadlines and observation PCs. Temporary instrumentation and the
`--stats` attribution showed why the scheduler/dispatch tier looked large:

- Every scheduled iteration scanned the full watch list (11 entries in every
  machine: the sideload hook plus ten TTY aliases) before dispatching.
- Every block entry recomputed the SR/CAUSE interrupt predicate, called
  `code_cache_lookup`, and ran `cpu_run_block`, which loaded 64 bytes of
  `BlockState` from `Cpu` and stored it back at block end.
- Temporary counters on the 20M-cycle ALU benchmark (`--path scheduled`)
  measured 9.95M block dispatches over 19.96M ops: the hot loop is a two-op
  self-branch (`beq zero,zero,-1; nop`), so per-block fixed cost is the
  dominant avoidable overhead.
- On a 1,200-field Crash run with `--stats`, the same counters measured 2.07M
  `cpu_run_until` calls, 16.6M scheduler iterations, 6.43M JIT entries, and
  10.15M precise steps over 679M cycles. The scheduler bucket absorbs one
  `rdtsc` per precise step and per JIT entry, so a substantial part of the
  reported 25-40% "scheduler" share is statistics instrumentation, not
  dispatch work. The genuine avoidable work is the per-iteration watch scan,
  the per-block predicate recompute, the lookup call, and the block-state
  round-trip; the measured theorems below are from unprofiled runs.

No 10x change exists in this tier: even eliminating the tier entirely only
removes its share of total runtime, and on real games the interpreter tier is
smaller than the JIT or raster tiers. The change lands only the measured wins.

Relevant contracts: `openspec/specs/emulator/block-execution/spec.md`,
`openspec/specs/emulator/machine/spec.md`, and
`ps1_docs/cpu/cpuspecifications.md` (load delay, exception/EPC and interrupt
rules).

## Goals / Non-Goals

**Goals:**

- Make observation-PC checks O(1) for the machine's watch list.
- Avoid recomputing the interrupt predicate on every block when interrupts are
  not pending.
- Avoid the per-block cache lookup and `BlockState` round-trip for consecutive
  interpreted blocks.
- Preserve exact guest state, cycles, watch stops, device boundaries, and
  single-step/block equivalence.

**Non-Goals:**

- No change to block building, block length, JIT code generation, device
  deadlines or batching, or the precise `cpu_step` interpreter.
- No change to the timing instrumentation API or its attribution buckets.
- No benchmark-specific fast path for the self-branch loop.

## Decisions

### D1 - Machine-built watch-PC hash

`cpu_watch_hash_build` fills a 64-slot open-addressed table with `pc | 1`
entries (watch PCs are word-aligned, so zero means empty). `Machine` owns the
table and rebuilds it from `machine_add_watch_pc`; `machine_run` passes it through
a new optional `CpuWatch::hash` pointer. `cpu_run_until` uses the hash when
present and falls back to the linear scan for direct test callers that pass only
`pc`/`count` (and for lists longer than 32, which the machine never has). The
machine's 11-entry list stays below 18% load, so a lookup is one multiply-shift
and one or two cached loads.

Rejected: caching the hash on the watch array pointer/count inside
`CodeCache`. A same-address, same-count array with different contents would go
stale; the machine-owned table has no such lifetime ambiguity.

### D2 - Cached interrupt predicate

`Cpu::irq_pending` stores `(SR.IEC ? CAUSE & SR_IP_bits : 0) & 0x700`. It is
refreshed wherever SR or CAUSE can change in guest execution: reset (zeroed),
`mtc0 SR`, `mtc0 CAUSE`, `rfe`, `take_exception`, and at run entry (for
debugger/host writes and device IRQ-line updates between runs). The scheduler
replaces the per-block `check_interrupt` call with one load/test; when pending,
it still calls the unchanged `check_interrupt`, which keeps its own check
because `cpu_step` also calls it directly. The field is 4 bytes and remains
within `DEBUG_MIRROR_STRIDE`.

### D3 - Interpreter successor prediction

`CachedBlock::chain_block` remembers the last resolved interpreter successor.
A predicted block is entered without `code_cache_lookup` or the fetch
eligibility check only when its `pc`, `code_generation`, `map_generation`,
nonzero `count`, and `trace` flag match the current run. Within one scheduled
call the generations cannot change without a device boundary returning control
to the caller, so the validation remains exact even though the link persists
across calls; a slot rebuilt for another PC fails the PC check. When running
interpreted code (`cache->jit == nullptr`), the link is also reset on block
build. The field is placed in the existing `CachedBlock` alignment padding
next to the JIT link; the block stays 448 bytes.

### D4 - Resident-state chained interpreter

`cpu_run_chained` handles the JIT-off, unprofiled, non-paranoid scheduled path
(the headless/benchmark path and `--jit off` games). Consecutive cacheable
blocks keep `BlockState` in a stack-local struct instead of writing it to `Cpu`
and reloading it at every boundary. Cold ops still call `step_cached_op`, which
synchronizes through `Cpu` as before; the block body was extracted into
`block_run_ops<SideExit>` shared with `cpu_run_block`, so both callers execute
the same per-op code. `Cpu` is synchronized before single-step instructions,
interrupt checks, watch stops, cold stops, immediate returns, budget returns,
and side exits continue in-register because the ops leave the normalized
linear state.

The generic `cpu_run_until` loop remains for the JIT-enabled, paranoid, disabled
cache, and stats paths and keeps the watch hash, interrupt gate, and
successor prediction. Correctness relies on the existing invariants that a
completed cached block leaves `in_delay_slot == false`, `delay_next == false`,
and `next_pc == pc + 4`; side exits set the same normalized fields. After a
completed block the runner clears `in_delay_slot` to match `cpu_run_block`'s
exit. The runner refuses chaining when paranoid verification is enabled so
every entry still re-reads guest words.

Rejected: reusing `jit_next_pc`/`jit_next_block` for the interpreter link. A
dedicated `chain_block` in the existing padding is clearer and avoids coupling
the two backends' validity rules.

## Measured Result

Paired runs alternate baseline and candidate binaries from the same session.
The baseline binary is the pre-change tree. Host frequency varies by 1.5-2x
between sessions on this laptop, so ratios are the meaningful metric.

### ALU benchmark (`--cycles 20000000`, 5 pairs, medians)

| Path | Baseline | Candidate | Ratio |
| --- | ---: | ---: | ---: |
| `tools/bench_interpreter_pairs.py --path all` | 92,137,895 cycles/s | 143,927,073 cycles/s | **1.562x** |
| `--path scheduled` | 86,911,203 cycles/s | 138,528,294 cycles/s | **1.594x** |
| `--path nocache` | 63,482,700 cycles/s | 70,794,234 cycles/s | **1.115x** |
| `--path jit` | 451,974,643 cycles/s | 454,164,998 cycles/s | 1.005x |

Intermediate measurement after D1-D3 (before D4): `--path all` 1.226x,
`--path scheduled` 1.488x (7 pairs); D4 raised the resident interpreter path
to 1.594x. `--path nocache` gains only from the watch hash because single-step
execution is otherwise untouched; `--path all` runs the same scheduled path
tested by the documented pair tool.

### Full-machine games

- Crash Bandicoot, 900 fields, `--jit off`, 3 pairs: 292.30 -> 360.70
  fields/s (**1.234x**). A later noisy session still won every pair
  (1.051x-1.311x, median 1.170x).
- Crash Bandicoot, 1,500 fields, default JIT, 5 pairs: 816.10 -> 853.60
  fields/s (1.046x median; the last three pairs were 1.046x-1.125x, the first
  two were host-contention outliers).
- Symphony of the Night, 400 fields, `--jit off`, 5 pairs: 437.90 -> 457.40
  fields/s (1.045x median; four of five pairs 1.028x-1.146x, one 0.915x
  outlier). SotN spends more time in rasterization, so dispatch is a smaller
  share.

Correctness:
- `ctest --test-dir out/build/x64-windows -R slopstation`: 17/17 pass. Only 17
  suites are registered in this worktree; the BIOS/ROM-dependent JaCzekanski,
  amidog, and SPU suites need the BIOS image and/or prebuilt ROMs that are not
  present here.
- `slopstation_test_peterlemon --manifest roms/tests/peterlemon_cpu_tests.txt`:
  29/29 pass.
- `slopstation_test_gpu --manifest roms/tests/gpu_tests.txt`: 19/19 pass.
- `slopstation_test`: base suite ok, including the block-versus-single-step
  differential tests, block-entry interrupt EPC, block flush, and scheduled
  watch/immediate/DMA/field runs that exercise `cpu_run_chained`.
- Byte-identical final PPMs and exact cycle totals versus baseline:
  - Crash 1,200 fields, JIT on: 679,389,273 cycles; PPM SHA-256 `3c1e61df...`.
  - Crash 600 fields, JIT off: 339,664,506 cycles; PPM `6f73624e...`.
  - Crash 600 fields, JIT off, `--trace`: 339,664,506 cycles; same PPM.
  - SotN 400 fields, JIT off: 227,230,841 cycles; PPM `4606a3f6...`.

## Risks / Trade-offs

- The chained runner bypasses `Cpu` between blocks, so every new exit path must
  flush `BlockState`. Side exits and cold stops were audited; the differential
  and game PPM checks cover the main paths. The generic loop remains for stats,
  JIT, disabled-cache, and paranoid runs, so those modes keep their previous
  structure.
- `irq_pending` depends on refresh discipline. All guest SR/CAUSE write paths
  refresh it, and run entry covers host/debug writes; `cpu_step` still uses its
  own predicate check so direct single-step callers are unaffected.
- `CachedBlock::chain_block` is a cache hint validated on every use; a reused
  slot, flushed generation, or mapping change falls back to
  `code_cache_lookup`, never directly to stale code.
- Host noise on the benchmark machine was large; the reported ratios come from
  alternating pairs, and the Crash JIT-off win reproduced across sessions.
