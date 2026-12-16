# Proposal

## Why

The scheduled run wakes the CPU at a fixed 768-cycle slow-device batch even
when no timer, SIO0, or CD-ROM event is due, so most slow-device wakeups do
no work and device reads can lag emulated time by up to 768 cycles. Deriving
exact next-event deadlines and materializing a device to the current cycle
when software accesses it would let idle frames sleep until a real event and
deliver timer, CD-ROM, and SIO0 events at their scheduled cycle, without
changing emulated totals or the precise stepping reference path.

## What Changes

- Replace the fixed 768-cycle slow-device deadline in the scheduled run with
  each slow device's exact next event: timer compare/overflow/gating events,
  SIO0 controller transfer window expiry, and CD-ROM command, seek, sector, and
  queue timing.
- Materialize a device to the current CPU cycle when software accesses its
  registers, so a scheduled run may sleep past internal ticks without serving
  stale counters, flags, or status. Register writes keep stopping the block and
  taking the immediate service path, including transitions that make queued
  CD-ROM work runnable.
- Keep GPU and SPU deadlines as they are, except that the GPU only needs a
  wake at the next scanline while a timer consumes hblank ticks; otherwise it
  advances to the next VBlank or field boundary in one step. Crossed scanline
  and VBlank counts remain exact.
- Preserve the fixed same-cycle service priority (GPU, slow devices, MDEC, DMA,
  SPU, interrupt sync), exact elapsed-cycle accounting for late events, and the
  existing block-boundary stop on pending interrupts and register writes.
- Keep `machine_step` as the per-instruction reference path; the change only
  optimizes the scheduled run.

### Out of scope

- SPU sample batching under the cycle clock; the SPU sample deadline (cycle
  clock) or host-request clock (host clock) is unchanged.
- New cycle-accurate CPU, bus, GPU, or SPU timing behavior beyond the event
  deadlines above.
- Changing the precise `machine_step` path or the gamepad/SIO0 protocol.
- Removing the `--trace-dev` sampling guarantee; it stays bounded while trace
  is active.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `emulator/machine`: scheduled runs wake at exact slow-device deadlines and
  maintain exact device state across long sleeps; scheduled batching no longer
  uses a fixed 768-cycle slow-device ceiling.
- `emulator/timers`: timer register reads and compare/overflow/gating events
  reflect exact elapsed cycles under scheduled runs; interrupt latency is no
  longer bounded by the old slow-device batch.
- `emulator/cdrom`: command pickup, seek completion, sector delivery, and
  queued cause timing are serviced at their exact cycles, and register reads
  materialize pending timers without polling.
- `emulator/sio0`: the controller transfer window request is raised at its
  exact cycle under scheduled runs while keeping the immediate byte exchange.

## Impact

- Emulator core: `src/emulator/machine.{h,cpp}`, `timers.{h,cpp}`,
  `cdrom.{h,cpp}`, `sio0.{h,cpp}`, `gpu.{h,cpp}`, and the bus/region read path
  used for device materialization. Follows `ps1_docs/system/timers.md`,
  `ps1_docs/gpu/timings.md`, `ps1_docs/cdr/cdromdrive-overview.md`, and
  `ps1_docs/sio/serialinterfacessio.md`.
- Tests/tooling: scheduled-vs-precise differential coverage in
  `src/tests/test_base.cpp` and timer/CD/SIO timing cases; debug-state schema
  updated only if machine fields change.
- No new dependencies, heap allocation, exceptions, or RTTI.
