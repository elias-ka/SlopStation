# Design

## Context

See `proposal.md` - Why. The current scheduled run computes five deadlines in
`machine_deadlines` (`src/emulator/machine.cpp`):

- GPU next scanline (`gpu_next_event_cycles`)
- slow devices at `slow_last_cycle + MACHINE_DEVICE_BATCH_CYCLES` (768)
- DMA (`dma_next_event_cycles`)
- SPU sample (`spu_next_sample_cycles`, cycle clock only)
- MDEC (`mdec_next_event_cycles`)

It runs the CPU to the minimum, then services due devices in fixed order:
GPU, slow devices (timers, SIO0, SIO1, CD-ROM), MDEC, DMA, SPU, then
interrupt synchronization. Every service uses the exact elapsed delta since
that device's cursor, so a block that overshoots a deadline does not drift.
Device register writes set `bus->immediate`, stop the block, and take
`machine_service_immediate`.

Constraints that shape this design:

- The precise `machine_step` path advances all devices every instruction and
  remains the reference for differential checks; it must not change.
- JIT chain dispatch and the block runner only stop on `cycles_total >=
  deadline`, `irq_pending != 0`, or `bus->immediate` (`src/emulator/jit_x64.cpp`,
  `src/emulator/cpu.cpp`). A block can therefore cross a deadline.
- Device registers are dispatched through `machine_*_read`/`machine_*_write`
  handlers in `src/emulator/machine.cpp`; RAM fastmem never reaches them.
- No heap allocation, exceptions, or RTTI in the core.

## Goals / Non-Goals

**Goals:**

- Remove the fixed 768-cycle slow-device wake; each slow device only stops the
  run at a cycle where it changes guest-visible state.
- Let the scheduler sleep arbitrarily long while keeping every device register
  access current at the access cycle.
- Coalesce GPU wakes when nothing consumes hblank ticks, while keeping crossed
  scanlines, hblank counts, VBlank IRQ, and frame boundaries exact.
- Keep exact late-event accounting, fixed same-cycle service order, and
  block-granular interrupt visibility.

**Non-Goals:**

- Batching SPU samples under the cycle clock or changing host-clock audio.
- More cycle accuracy than the existing per-device models.
- A generic event queue or new scheduling subsystem; the deadline set stays
  small and state-derived.
- Changing the precise `machine_step` behavior or the DualShock/SIO0 protocol.

## Decisions

### D1 - Keep state-derived deadline queries, not an explicit event queue

`machine_deadlines` gains separate per-source deadlines (GPU, timers, SIO0,
CD-ROM, DMA, SPU, MDEC) instead of a shared `slow` 768-cycle slot. Each source
exposes a pure query derived from current device state and its cursor. Minimum
selection remains a short fixed comparison over a stack `MachineDeadlines`
struct.

Why: the hardware state stays the single source of truth. Register writes do
not need to arm or cancel scheduled entries, overshooting blocks need no
invalidation, and there is no duplicate timing state to drift. A heap or
arena-backed event array would add bookkeeping without reducing wakes; the
wake reduction comes from exact deadlines and materialize-on-access. Arena
ownership is unchanged: the only new state is scalar `u64` cursor fields in
`Machine` (persistent arena memory).

Alternative considered: fixed-slot arena event array indexed by source. It
would be allocation-free and cache-hot, but offers no advantage over a
min-of-N query for N <= 7 while introducing generation/invalidations on every
register write. Rejected for now; if the source count later grows past the
fixed set, the same query interface can back a fixed slot array.

### D2 - Per-device cursors in `Machine`

Replace `slow_last_cycle` with separate cursors for the devices that can be
materialized independently (`timers_last_cycle`, `sio0_last_cycle`,
`cdrom_last_cycle`). Keep `gpu_last_cycle`, `dma_last_cycle`, `spu_last_cycle`,
`mdec_last_cycle`. Replace the shared `hblank_cursor`/`vblank_cursor` with
timer-specific cursors (or keep them only on the timer path) so a timer
materialization does not consume another device's event counts.

At `machine_run` start (`!scheduler_started`), after flushing the precise
path's residual timer batch, set every cursor to the current `cycles_total`
and align the timer hblank/VBlank cursors with `gpu.hblank_count` /
`gpu.vblank_count`, as today. `machine_step` never touches these cursors
(they are reset when the scheduled path next starts).

### D3 - Materialize the addressed device on every device register access

Each `machine_*_read` / `machine_*_write` handler calls a device sync helper
before reading or writing when the scheduled run is active. Sync helpers
advance from the device's own cursor to `machine->cpu.cycles_total` with the
exact delta, update the cursor, and update derived IRQ line state.

Dependencies and details:

- **GPU:** `gpu_step(gpu, delta)` advances all crossed scanlines; on a VBlank
  start raise `INTERRUPTS_IRQ_VBLANK` and `spu_flush`. GPUSTAT bit 31/13 and
  readbacks then reflect the access cycle.
- **Timers:** materialize the GPU first if the timer configuration depends on
  hblank/VBlank events, so crossed hblank/VBlank counts are exact even inside
  an overshooting block. Then call `timers_step` with the exact delta and
  hblank/VBlank delta, and raise timer IRQs for the returned mask. Timer
  register reads/flag clears and mode/counter/target writes then act on
  materialized state.
- **SIO0:** advance `irq_wait_cycles` to now; expiry sets the request and
  clears the live `/ACK` latch before the access.
- **CD-ROM:** advance command/promotion/spacing/seek/sector timers and run any
  state transitions that therefore become runnable (response promotion,
  queued command pickup, seek/sector completion) before the access. This also
  handles clearing a visible cause: `machine_service_immediate` materializes
  CD-ROM so a queued command or cause runs in the same service pass.
- **DMA / MDEC / SPU:** advance by exact delta on register access; SPU only
  advances under the cycle clock (host clock advances from `machine_audio_sync`
  only). SPU voice/transfer IRQ lines are synchronized after materialization.
- After materializing, synchronize affected IRQ lines (`sync_*_irq`) so
  interrupt state is ready for the next block boundary. Raising an interrupt
  inside a read handler is safe: the CPU observes it at the next block
  boundary, matching the existing interrupt-observation granularity.

Device accesses are cold relative to CPU instructions, and each device's idle
step already has an early-out; the sync helper also returns immediately when
the device cursor already equals `cycles_total`. Materialization is skipped
entirely while `scheduler_started` is false (precise stepping).

Alternative considered: materialize the whole machine on every device access.
Simpler to reason about, but it would advance every device (including SPU
samples) on frequent GPU/IO writes. Per-device sync with the timer→GPU
dependency keeps the common access cheap while preserving exact state.

### D4 - Exact next-event queries

Each query returns a delta from the device's cursor, clamped to zero when due.
Queries must round toward an earlier cycle when the conversion from ticks to
cycles is not integral; an early wake is harmless because service uses the
exact delta, while a late wake would delay an event.

- **Timers:** for each channel compute the earliest future cycle that changes
  observable state: compare (`counter` reaches `target`, including the full
  16-bit wrap when target equals counter), overflow (`0xFFFF`), gating
  transitions (`GATF`/`GATM`), and the `GATF`/`GATM=3` start event. Convert
  ticks to cycles for the selected source:
  - system clock: one tick per cycle;
  - Timer2 prescaler: account for `sub_cycles` remainder (`/8`);
  - Timer0 dotclock: account for `ext_accumulator` (`11/7`, rounded early);
  - Timer1 hblank: events occur only on scanline crossings; the query reports
    a hblank dependency rather than a cycle count.
  `timers_needs_hblank(Timers const*)` is true when any channel consumes
  hblank ticks (`EXTC` on Timer1, or hblank gating on Timer0). Flags are
  guest-visible (`EQUF`/`OVFF` on mode read) even without IRQ enable, so
  compare/overflow are always events; one-shot/toggle/pulse IRQ rules only
  affect what the service does at that event. Pulse `INTF` restoration is
  treated as a following-cycle event (or applied on the next materialization)
  so it matches precise stepping.
- **SIO0:** `irq_wait_cycles` while nonzero and pending; none otherwise.
  A latched request with no timer is immediate (no scheduled wake).
- **CD-ROM:** minimum nonzero of `command_timer`, `promote_timer`,
  `interrupt_spacing`, `seek_timer` (while seeking), and `sector_timer`
  (while reading), or zero when `cdrom_step_active` has runnable queued work
  with expired timers. An idle drive contributes no deadline.
- **GPU:** if `timers_needs_hblank(machine)` the deadline is the next scanline
  (`gpu_next_event_cycles` as today); otherwise it is the next guest-visible
  GPU boundary: the next VBlank start (`Y2` entry) or the field wrap. GPUSTAT
  reads materialize the GPU, so per-scanline status bits remain exact without
  waking the scheduler.
- **DMA / MDEC / SPU:** existing queries are kept unchanged. SPU keeps the
  768-cycle sample deadline under the cycle clock and contributes no deadline
  under the host clock.

### D5 - Service order, trace sampling, and stop conditions

`machine_service_due` retains the fixed order: GPU, then slow devices in
timers/SIO0/SIO1/CD-ROM order, MDEC, DMA, SPU, then interrupt synchronization.
When several deadlines are due, only the due sources are serviced (or the
slow pass advances all three slow devices by their own exact deltas, which is
equivalent and keeps their relative order). Each service sets its cursor to
`now` and recomputes its next deadline from the new state, so a late block
preserves exact totals.

`--trace-dev` previously relied on the 768-cycle slow deadline as its maximum
sampling interval. When `trace_dev` is non-null only, include a trace sampling
deadline of `trace_last_cycle + MACHINE_DEVICE_BATCH_CYCLES` and advance the
cursor when sampled. Normal runs pay only the existing null check.

Watch-PC, immediate-store, frame-boundary, and cycle-budget stop behavior is
unchanged. When `machine_run` services an immediate register write, it now
also materializes the written device so the transition (for example CD cause
clear) is complete before the next block.

## Risks / Trade-offs

- **Deadline query is early/late due to rounding** → Queries round toward the
  earlier cycle; service always uses exact elapsed deltas and recomputes from
  state, so early wakes cost only a scheduler stop and late rounding is
  prevented by design.
- **Device access materialization adds work to hot MMIO loops** → Cold
  relative to CPU execution; early-out when cursor equals `now`; per-device
  sync avoids touching unrelated devices; measure with the existing benchmark
  profile before/after.
- **Timer materialization needs GPU scanline state** → Materialize the GPU
  first when a hblank/VBlank-dependent timer is touched, including raising
  VBlank IRQ at a crossed scanline; verify against precise stepping.
- **Timer gating/pulse edge cases diverge from per-tick stepping** → Build a
  differential test comparing scheduled runs against `machine_step` for
  gated, pulsing, dotclock, prescaler, and hblank-source modes and boundary
  cases (target equals counter, target zero, overflow).
- **CD-ROM or SIO0 state transitions missed when timers expire** →
  `cdrom_next_event_cycles`/`sio0` queries return zero for runnable state; add
  tests for pickup expiry, cause clearing, sector spacing, seek completion,
  and controller window expiry under long idle runs.
- **More deadline fields exposed to debug state** → Any new `Machine` cursor
  fields follow the existing debug-state schema/omit policy; regenerate the
  schema if needed.

## Open Questions

None. Hardware timing constants and models are those already implemented
(`ps1_docs/system/timers.md`, `ps1_docs/gpu/timings.md`,
`ps1_docs/cdr/cdromdrive-overview.md`, `ps1_docs/sio/serialinterfacessio.md`).
