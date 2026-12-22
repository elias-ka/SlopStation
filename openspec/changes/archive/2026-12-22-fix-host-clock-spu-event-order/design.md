# Design

## Context

`session_run` previously called `machine_audio_sync(machine, wanted)` at the
start of every field. `machine_audio_sync` ran `spu_advance_frames`, which
flushed the whole requested burst before the CPU executed the field. The SPU
processes pending KON/KOF masks at the next sample tick, so both masks written
by guest software during one field were applied together to that first sample:
KON started attack at level zero and the pending KOF immediately entered
release at level zero, producing silence. On the cycle clock those writes are
separated by elapsed CPU cycles and sample ticks, so the same voice plays.

## Decisions

- **Spread the field deficit over CPU progress.** At the field start, read the
  host's requested frame count (`wanted`) and the GPU's cycles to field wrap.
  While the field runs in scheduled chunks of `32,768` CPU cycles (about 1 ms),
  advance the SPU by `floor(wanted * elapsed / field_cycles) - produced`.
  Force any remainder at the field boundary. The total per field stays exactly
  `wanted`, and the host queue still determines production.
- **Advance without flushing; flush once per field.** `machine_audio_advance`
  steps the SPU and updates SPU IRQ state without calling `spu_flush`;
  `machine_audio_flush` flushes the stage at the field boundary. The 256-frame
  stage still pushes blocks during long fields, so host queue traffic keeps its
  existing cadence.
- **Publish SPU IRQ after each chunk.** `machine_audio_advance` calls
  `sync_spu_irq` and `interrupts_update_cpu`, and marks the SPU deadline and IRQ
  dirty for the cached scheduler so a pending IRQ is visible to the guest
  between chunks. `machine_audio_sync` keeps its exact contract for the SPU
  runner and tests by advancing then flushing.
- **Keep the chunk interval fixed in CPU cycles.** `32,768` cycles separates
  sound-effect key-on/key-off pairs that span more than roughly a millisecond
  while keeping `machine_run` entries to about 17 per NTSC field. Tiny effects
  shorter than one chunk may still share a sample tick, matching the host
  clock's bounded granularity. Precise stepping checks the same threshold and
  advances at most once per chunk.

## Risks / Trade-offs

- More `machine_run` entries per windowed field (about 17 instead of 1) add
  small scheduler overhead; the total emulated work and audio frame count are
  unchanged.
- Chunk frames are scaled by `field_cycles`; if a field overruns, the remainder
  is produced at field end, preserving the exact requested total and bounded
  host queue latency.
- Headless and cycle-clock runs are unaffected (`wanted` is zero and the pacer
  stays inactive).
