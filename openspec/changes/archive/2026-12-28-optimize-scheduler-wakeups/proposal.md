# Proposal

## Why

In the default cycle SPU clock, `machine_run` wakes on the SPU sample deadline
every 768 CPU cycles (`SPU_SAMPLE_CYCLES`). A profile run of a 120-field BIOS
session recorded 89,755 device services (~748 per field), with scheduler and
sync accounting dominating the headless run and `machine_service_due` averaging
~43.5 ns of sync work per service. Each wake recomputes all device deadlines,
binds/unbinds and reclaims the JIT through function pointers, and synchronizes
every interrupt source and the CPU interrupt line even when only the SPU sample
deadline fired and nothing changed.

The hosted window usually selects `SpuClock::Host`, but headless CLI, tests,
`--no-audio`, A/V sync fallback, and benchmark runs use the cycle clock. The
per-wake work is also paid for timer, GPU, CD-ROM, SIO, DMA, and MDEC deadlines.

## What Changes

- Widen or suppress the cycle-clock SPU deadline when the SPU is idle: with no
  pending/playing voices, no active CD audio/XA source, and no observable SPU
  IRQ state, advance silent output in batches or at the next observable SPU
  event instead of waking every 768 cycles. Preserve on-demand SPU sync for
  register reads/writes and exact audible/host-clock output.
- Cache device deadlines and event state in `Machine`; on a service, recompute
  only devices whose next-event input can have changed, and avoid touching
  unchanged timer/GPU/SIO/CD/DMA/MDEC event calculations. Keep an exact-event
  fallback for device writes and mode changes.
- Make interrupt-level synchronization event-driven: track dirty/raised device
  IRQ sources and call `sync_gpu_irq`, `sync_cdrom_irq`, `sync_spu_irq`,
  `sync_sio_irqs`, and `interrupts_update_cpu` only when a source or level can
  have changed, instead of on every device service.
- Move `JitBackend::bind`/`unbind`/`reclaim` and run-entry `refresh_irq_pending`
  out of the per-deadline `cpu_run_until` call into the enclosing
  `machine_run` session so a run with many device deadlines does not repeat
  host-side JIT setup. Keep the C/JIT safe-point contract intact.
- Add profiler/bench coverage for idle-SPU and active-audio scheduling and
  verify device timing tests remain unchanged.

Explicitly out of scope: changing device timing, interrupt latency contracts,
the cycle-vs-host SPU clock choice, nested/concurrent servicing, or adding
threaded devices. The precise `machine_step` reference path is not changed
except where shared service helpers are reused.

Affected subsystem: scheduler and device service (`src/emulator/machine.cpp`,
`src/emulator/machine.h`), timers and interrupt line updates (`timers.cpp`,
`interrupts.cpp`), SPU deadline reporting (`spu.h`/`spu.cpp`), JIT run entry
(`cpu.cpp`/`jit_x64.cpp`), and benchmark/profile reporting.

Hardware references: `ps1_docs/system/timers.md`, `ps1_docs/system/interrupts.md`,
`ps1_docs/gpu/timings.md`, `ps1_docs/spu/soundprocessingunitspu.md`, and
`ps1_docs/cdr/cdromdrive.md` (SPU/CD interrupt and sector timing).

## Capabilities

### New Capabilities

- None. This is an internal scheduling/performance change with no
  guest-visible behavior change; `.openspec.yaml` sets `skip_specs: true`.

### Modified Capabilities

- None.

## Impact

- `src/emulator/machine.cpp`, `src/emulator/machine.h`: cached deadlines, dirty
  IRQ tracking, run-session JIT setup, idle-SPU deadline policy.
- `src/emulator/spu.cpp`, `src/emulator/spu.h`: idle/batch sample advancement
  and next-observable-event reporting.
- `src/emulator/cpu.cpp`, `src/emulator/jit_x64.cpp`: split/prepared run entry
  without per-deadline bind/reclaim churn.
- `src/emulator/timers.cpp`, `src/emulator/interrupts.cpp`: dirty/hint helpers.
- `src/tools/benchmark.cpp`: profile/bench evidence for service counts and
  wall time.
