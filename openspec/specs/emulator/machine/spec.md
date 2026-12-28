# emulator/machine Specification

## Purpose

Owns the persistent arena that backs all emulated state, and defines machine creation, reset, and per-frame lifetime boundaries.

## Requirements

### Requirement: Machine owns long-lived state
A machine SHALL allocate all long-lived emulated state from a persistent arena bound at creation. Creating or resetting the machine SHALL NOT use general-purpose heap allocation.

#### Scenario: Create a machine
- **WHEN** a machine is created with a persistent arena
- **THEN** the machine, its buses, CPUs, and device state live in persistent arena memory

#### Scenario: State survives frames
- **WHEN** multiple emulated frames run
- **THEN** long-lived machine state remains valid without reallocation between frames

### Requirement: Reset restores power-on state
Resetting a machine SHALL restore CPU and device state to their documented power-on values while preserving arena ownership and allocated storage capacity.

#### Scenario: Reset after mutation
- **WHEN** CPU registers and device state have been modified and the machine is reset
- **THEN** registers and device state return to power-on values without reallocating persistent storage

### Requirement: Devices do not allocate independently
Device state SHALL be owned by the machine and stored in persistent arena memory. Devices SHALL NOT allocate independent long-lived state while the machine is running.

#### Scenario: Frame execution does not allocate
- **WHEN** a frame runs with devices active
- **THEN** no new persistent allocation occurs outside the machine's arenas

### Requirement: Machine steps advance time by the CPU step's cycles

A machine step SHALL account for the cycle count reported by the CPU step and
return that count. The GPU, timers, SIO0, CD-ROM, and DMA SHALL advance by the
cycles they have not yet consumed, on that step or at a device boundary at most
768 cycles later. The SPU SHALL advance by those cycles under the cycle clock,
and only on host request under the host clock. Device time SHALL NOT advance by
a fixed per-step constant, and batching SHALL NOT drop cycles.

#### Scenario: Integer step

- **WHEN** the CPU executes a NOP
- **THEN** every device is owed one more cycle

#### Scenario: Load step

- **WHEN** the CPU executes a load from main RAM
- **THEN** every device is owed seven more cycles

#### Scenario: Batch boundary

- **WHEN** 768 cycles of NOPs have executed since the last device update
- **THEN** every device has advanced by exactly 768 cycles

#### Scenario: Field cadence

- **WHEN** the machine runs NOPs until one NTSC field completes
- **THEN** the elapsed cycles match the documented field duration

#### Scenario: DMA completion follows instruction time

- **WHEN** a DMA transfer is started by an instruction step
- **THEN** its completion interrupt arrives after the transfer's emulated duration in those same cycles

#### Scenario: Audio follows instruction time

- **WHEN** 768 cycles have elapsed on a machine using the cycle clock with an audio sink
- **THEN** the SPU has delivered one stereo frame to that sink

#### Scenario: Host clock replaces instruction time for the SPU

- **WHEN** a field runs on a machine using the host clock and the host requests 735 frames afterward
- **THEN** the SPU advances by exactly 735 frames while the other devices advance by the field's cycles

### Requirement: Scheduled runs advance devices by their deadlines

The machine SHALL provide a scheduled run that executes CPU work until the
next device deadline and advances each device by the exact elapsed cycles.
Deadlines SHALL derive from device state: GPU boundary, DMA completion, SPU
sample under the cycle clock, and each timer, SIO0, and CD-ROM next observable
event. No cycles SHALL be dropped when an event is serviced late. Under the
host clock the SPU advances from the host request instead of a sample deadline.

#### Scenario: Device deadline

- **WHEN** the scheduled run executes CPU work until a device's deadline
- **THEN** that device advances by the exact cycles elapsed since its previous service

#### Scenario: GPU scanline and field boundary

- **WHEN** the next GPU deadline is reached
- **THEN** the GPU advances every crossed scanline and the field boundary sets the frame-ready flag

#### Scenario: SPU sample deadline

- **WHEN** the scheduled run reaches an SPU sample deadline under the cycle clock
- **THEN** the SPU produces the same number of stereo frames as per-instruction stepping over the same cycles

#### Scenario: Slow-device event deadline

- **WHEN** the next timer compare, SIO0 transfer-window expiry, or CD-ROM timer or delivery event is due
- **THEN** the scheduled run stops at that cycle and the device advances by the exact elapsed cycles

#### Scenario: DMA and interrupt effects are immediate

- **WHEN** an instruction stores to a device register that starts a DMA transfer or acknowledges an interrupt
- **THEN** the effect is serviced before the next CPU block executes

#### Scenario: Late event keeps the total exact

- **WHEN** a block ends after a device deadline has passed
- **THEN** the device is serviced with the full elapsed cycle count and the next deadline is recomputed from its new state

### Requirement: Scheduled batching preserves device deadline precision

A scheduled run SHALL NOT poll the slow devices on a fixed cycle ceiling. When
no slow-device event is due, a scheduled run SHALL NOT stop for timers, SIO0,
or CD-ROM. Every device SHALL be advanced by the exact elapsed cycles when
serviced, and no deadline SHALL be skipped or rounded away. Same-cycle services
keep the fixed priority GPU, slow devices, MDEC, DMA, SPU, then interrupt
synchronization.

#### Scenario: No slow-device polling wake

- **WHEN** no timer, SIO0, or CD-ROM event falls within the run budget
- **THEN** the scheduled run does not stop at a 768-cycle slow-device boundary

#### Scenario: GPU scanline

- **WHEN** a scheduled run reaches a GPU scanline deadline (a timer consumes hblank ticks)
- **THEN** the GPU advances by the exact elapsed cycles and the slow devices advance by at most the same elapsed cycles

#### Scenario: SPU sample

- **WHEN** a scheduled run reaches an SPU sample deadline under the cycle clock
- **THEN** the SPU produces the same number of stereo frames as per-instruction stepping over the same cycles

#### Scenario: GPU advances without per-scanline wakes

- **WHEN** no timer consumes hblank ticks and no other deadline falls sooner
- **THEN** the GPU advances every crossed scanline to the next VBlank or field boundary in one service

#### Scenario: GPU advances with hblank-dependent timers

- **WHEN** a timer consumes hblank ticks under the scheduled run
- **THEN** the GPU advances at each scanline deadline so the timer receives the exact crossed hblank count

#### Scenario: Slow-device lateness

- **WHEN** the CPU block overshoots a slow-device event deadline
- **THEN** the timers, SIO0, or CD-ROM receive the full elapsed cycle count, so their state does not drift

#### Scenario: Timer interrupt latency

- **WHEN** a timer compare or overflow event falls inside a CPU block
- **THEN** the interrupt is raised at the block boundary following the event cycle, not delayed to a fixed batch boundary

### Requirement: Scheduled runs stop at external boundaries

A scheduled run SHALL stop at a field boundary, at a registered observation PC,
or when its cycle budget is exhausted. It SHALL report the cycles it consumed,
and observation granularity SHALL be bounded by one executed block.

#### Scenario: Frame boundary

- **WHEN** a scheduled run reaches a field boundary
- **THEN** it stops with the frame-ready flag set and reports the elapsed cycles

#### Scenario: Observation PC

- **WHEN** the next instruction is a registered observation PC
- **THEN** the run stops before executing it and reports the stop

#### Scenario: Cycle budget

- **WHEN** a scheduled run consumes its cycle budget
- **THEN** it stops and reports the consumed cycles without dropping device time

#### Scenario: Interrupt observation is block-granular

- **WHEN** a device raises an interrupt between two CPU blocks
- **THEN** the interrupt is visible at the next block boundary and is taken before that block executes

#### Scenario: Precise stepping is preserved

- **WHEN** a caller uses the one-instruction machine step
- **THEN** the device advance and cycle reporting retain the existing per-instruction behavior

### Requirement: Device state is materialized at guest register access

When software reads or writes a timed device register under the scheduled run,
the addressed device's state SHALL reflect the current CPU cycle before the
access takes effect, even when the scheduler has not serviced that device for
many cycles. Materialization SHALL use the exact elapsed cycles and crossed
hblank or VBlank events and SHALL NOT drop device time.

#### Scenario: Timer counter read after a long sleep

- **WHEN** software reads a free-running timer counter after many cycles with no timer event due
- **THEN** the returned counter includes every elapsed tick up to the access cycle

#### Scenario: CD-ROM status read after idle time

- **WHEN** software reads a CD-ROM status register after time has elapsed since the last service
- **THEN** any timer that expired in between is reflected in the returned state

#### Scenario: Write lands on materialized state

- **WHEN** software writes a timed device register after an idle interval
- **THEN** elapsed device time is applied before the write, so the write cannot rewind or skip prior events

### Requirement: Zero-cycle device deadlines make progress

When a device reports a next event of zero cycles at the current CPU cycle, a
scheduled run SHALL service that event at the current cycle and make progress
instead of repeatedly selecting the same deadline without advancing.

#### Scenario: Zero-cycle DMA retry

- **WHEN** an MDEC-out DMA wait is active with zero remaining cycles
- **THEN** the scheduler ticks the DMA at zero cycles and either completes the
  transfer or re-arms the retry with a future deadline

#### Scenario: Zero-cycle MDEC macroblock

- **WHEN** MDEC decoding has accumulated a full macroblock budget at the
  current cycle
- **THEN** the scheduler drains the macroblock at that cycle and updates the
  MDEC deadline
