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
