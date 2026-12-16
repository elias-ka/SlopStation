## MODIFIED Requirements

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

## ADDED Requirements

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
