# Design

## Context

See `proposal.md` - Why. `machine_run` loops over absolute device deadlines.
`machine_deadlines` computes GPU, timer, SIO0, CD-ROM, DMA, SPU, MDEC, and trace
deadlines every iteration. With `SpuClock::Cycle`, `spu_next_sample_cycles`
returns a deadline at most 768 cycles away even when the SPU has no active
voices. `machine_service_due` conditionally calls device syncs but then always
calls `sync_gpu_irq`, `sync_cdrom_irq`, `sync_spu_irq`, `sync_sio_irqs`, and
`interrupts_update_cpu`. `cpu_run_until` calls `cache->jit->reclaim(buffer)`,
`bind`, and `unbind` (plus `refresh_irq_pending`) on every invocation.

The scheduler is deliberately event-granular: device cursors are absolute and
serviced with true elapsed deltas, so widening an event is only safe when the
device cannot produce an observable change before the new deadline.

## Goals / Non-Goals

**Goals:**

- Reduce the number of scheduler entries and the work per entry without
  changing the timing of observable device state, interrupts, or audio.
- Keep exact deadlines for active devices and on-demand synchronization for
  guest register accesses.
- Keep all state in `Machine`/arena-owned structs; no heap allocation or new
  thread.

**Non-Goals:**

- No cycle-accurate device timing rewrite or instruction-level device stepping.
- No change to `machine_step` reference semantics beyond shared helper cleanup.
- No batching of active voice output in a way that changes sample values or
  SPU IRQ timing.
- No host audio resampler or SDL changes.

## Decisions

### D1. Idle-SPU cycle-clock batching

An SPU sample tick only produces an observable change when a voice is active or
pending key-on/key-off, noise/CD audio is being mixed, an SPU transfer is busy,
or the IRQ latch/ATEN enable state can change. Add an `spu_next_observable_cycles`
style query used by `machine_deadlines`:

- when the SPU is idle (no active/pending voices, no sweep, no IRQ enabled that
  can be set, no CD source advancing), the cycle-clock deadline is extended to
  the next field/audio/scheduler synchronization point;
- the idle `spu_step` path advances the sample accumulator and can emit silent
  stage frames in bulk (or defer silent output to the next flush) without
  iterating per-sample device state;
- any SPU register write/read still calls `machine_sync_spu`, which advances the
  SPU to the current cycle on demand and computes key-on/pending/sample effects
  exactly before the access;
- when a voice is active, or an SPU IRQ/status poll could observe a sample
  boundary, retain the 768-cycle deadline (or compute the next observable
  sample/IRQ point). This preserves existing SPU timing tests and audio hashes.

`SpuClock::Host` remains deadline-free as today; `machine_audio_sync` keeps its
exact requested-frame behavior.

### D2. Cached event deadlines and incremental recomputation

Store the last-computed next deadline per device and a dirty bitmask in
`Machine`. Inputs that change a deadline mark that device dirty:

- device register writes/reads that alter mode/state (GPU display mode, timer
  mode/counter/target, SIO control, CD command/mode, DMA start/delay, SPU
  control/KON/KOF, MDEC command);
- device service updating its cursor/active state;
- trace enable/disable and field mode changes.

`machine_deadlines` recomputes only dirty entries and clamps overdue entries to
`now` as today. A debug/benchmark safety mode can force full recomputation to
validate equivalence. The cached fields live directly in `Machine` (no
allocation); dirty bits are initialized at reset/machine creation. This removes
per-service calls to `timers_next_event_cycles` (which loops all three timer
channels), `gpu_next_deadline_cycles`, and the other inactive device queries.

### D3. Dirty interrupt synchronization

Maintain a per-machine bitmask of interrupt sources whose level or latched
state changed since the last CPU line update:

- GPU request line changes in `sync_gpu_irq`;
- CD level `(HINTSTS & HINTMSK) != 0` in `sync_cdrom_irq` and `cdrom_write`;
- SPU level `spu->irq && ATEN` in `sync_spu_irq`/`spu_write`;
- SIO0/SIO1 lines in their handlers;
- timer compare/overflow rising edges from `raise_timer_interrupts`;
- external I_STAT/I_MASK acknowledges and DMA bus error/summary changes.

`machine_service_due` only runs the corresponding sync function when its device
was serviced or its dirty bit is set, and calls `interrupts_update_cpu` only
when the computed `(status & mask) != 0` level differs from `cpu_line` or a
latched status bit changed. Level sources are still refreshed on every relevant
service so pulses cannot be missed; the saved work is the unconditional
cross-device sync on unrelated deadlines. Keep `machine_service_immediate` fully
synchronizing because device writes can change levels immediately.

### D4. Run-session JIT setup

Split `cpu_run_until` into a prepared execution entry that assumes the JIT
backend is bound/reclaimed and `irq_pending` is fresh. `machine_run` performs
bind/reclaim/refresh once at the start of a scheduled session and unbinds in a
`DEFER` on exit; the inner deadline loop calls the prepared entry. If a guest
action changes mapping/generation, the prepared entry returns its stop reason so
the outer loop can rebind or flush as needed. The existing public
`cpu_run_until` keeps its current one-call contract for tests/tools by wrapping
setup + prepared entry.

Data ownership: all new cache/dirty fields are plain fields in `Machine`
(persistent arena object); SPU/batch state stays in existing `Spu` arrays. No
new arena blocks are allocated on the hot path.

### D5. Alternatives considered

- **Double the SPU deadline unconditionally:** rejected; active-voice audio and
  SPU IRQ timing would shift relative to register accesses and test expectations.
- **Skip device sync entirely on non-due deadlines:** rejected; level interrupt
  sources and pending DMA/CD side effects require the existing due-service
  checks.
- **Move JIT bind/unbind into the JIT generated prologue:** rejected as larger
  ABI churn; hoisting to the enclosing run loop gets most of the benefit with
  existing fault-handler bind semantics preserved at run boundaries.

## Risks / Trade-offs

- [Idle-SPU classification misses an observable event] -> Derive the idle
  predicate from the same masks and flags used by `spu_sample_tick`, and add
  tests for key-on/key-off, ENDX/ENVX reads, IRQ address reach, noise/CD audio,
  and transfer-busy status; on any doubt keep the 768-cycle deadline.
- [Cached deadline goes stale after a device write] -> Every mode/state write
  marks its device dirty; add a debug/validation mode that recomputes all
  deadlines and asserts equality over the existing test ROMs and a game trace.
- [Dirty IRQ bit misses a level pulse] -> Level sources are still evaluated
  when their device is serviced; only unrelated sync calls are skipped.
  Interrupt tests (`ps1_docs/system/interrupts.md`) and machine tests gate this.
- [Prepared JIT entry outlives mapping/state changes] -> Prepared entry returns
  on mapping/generation changes and the outer loop rebinds exactly as today.
- [Measurements confounded by `--profile` overhead] -> Use service counts and
  unprofiled paired wall/field runs for the performance gate; keep profile
  deltas as supporting evidence.

## Implementation notes

- D1: `spu_sample_idle` checks active/pending/sweep/noise masks, transfer and
  FIFO state, observable latched IRQ state, and the optional CD source activity
  predicate. Idle `spu_step` fills zero stage frames in blocks;
  `spu_next_observable_cycles` returns a 256-frame silent batch deadline while
  active samples/events retain the 768-cycle deadline. `machine_run` materializes
  the SPU to the exact end of a run so budget/short runs keep exact silent frame
  counts, and scheduled VBlank now materializes the SPU before flushing the
  stage. `machine_sync_cdrom` materializes the SPU before CD state can start or
  stop CD-DA/XA so idle-batched silent intervals are not replayed as audio.
- D2: cached raw deadlines live in `Machine` with a per-device dirty mask.
  Device sync/read/write handlers, DMA side effects, trace sampling, and mode
  changes mark their device dirty; `--validate-scheduler` recomputes all
  deadlines and asserts cached/full equality.
- D3: `machine_service_due` evaluates interrupt-level syncs only for serviced
  devices or dirty sources, calls `interrupts_update_cpu` only on status/line
  change, and refreshes `cpu->irq_pending` whenever the live line changes.
  `machine_service_immediate` remains fully synchronizing.
- D4: `cpu_run_session_begin`/`end` own generation reconciliation, JIT
  reclaim/bind/unbind, watch-cache install, and `refresh_irq_pending`;
  `cpu_run_prepared` is the per-deadline loop. A mapping/code-generation change
  returns `CacheInvalidated` and `machine_run` starts a fresh session.

## Verification results

- Baseline commit `b0a2d6c`, paired on the same host:
  - 120-field game workload (`CPUTest/CPU/ADDU`): 89,726 services
    (747.7/field), ~43.9 ns/sync, profile sync 3.2% (3 ms).
  - After: 1,516 services (12.6/field; 59.2x fewer), ~24-35 ns/sync, profile
    sync <0.1% (<1 ms); deadline mix GPU 240, timer 1,036, SPU 240.
  - Paired 600-field game wall time: baseline median 0.646 s (928 fields/s),
    new median 0.564 s (1,064 fields/s), ~12.7% lower wall time.
  - Paired headless `--path all --cycles 20000000 --jit on`: scheduled median
    0.156 s -> 0.138 s (~11.5% faster), JIT median 0.042 s -> 0.036 s
    (~14.3% faster), with identical cycles/compiles/patches/state.
  - Active-SPU game workload (`SPU/PlayADPCMSample`, 300 fields): baseline
    median 0.194 s vs new 0.197 s (within host noise), active SPU still wakes
    on its 768-cycle sample deadline.
- `ctest --test-dir out/build/x64-windows -R slopstation`: 23/23 pass, including
  both SPU audio clock modes, all CPU/GPU/BIOS ROM suites, and the new idle/active
  SPU and validation tests.
- `slopstation_test_spu --bios roms/SCPH1001.BIN --manifest
  roms/tests/spu_audio_tests.txt --dump-wav ...` produced byte-identical WAV
  SHA-256 hashes versus baseline for all three tests in both cycle-clock and
  host-clock modes (after the final VBlank SPU materialization).
- `--validate-scheduler` passed on `--path game --profile` and
  `--path all --profile --stats` with no cached/full deadline or IRQ mismatch.
