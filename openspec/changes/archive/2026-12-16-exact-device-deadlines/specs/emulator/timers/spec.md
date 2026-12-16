## ADDED Requirements

### Requirement: Timer reads materialize elapsed time exactly

Under the scheduled run, a timer register read SHALL first advance the
addressed channel to the current CPU cycle using its selected clock source,
prescaler or dotclock/hblank rate, and gating state, including any hblank or
VBlank events crossed since the last timer update. The returned counter, mode
bits, flags, and subsequent flag clearing SHALL equal the result of
per-instruction stepping to the access cycle.

#### Scenario: Free-running counter after an idle interval

- **WHEN** software lets a system-clock timer free-run with no event due and then reads its counter many thousand cycles later
- **THEN** the counter includes every elapsed tick up to the read cycle

#### Scenario: Compare flag visible on first read

- **WHEN** a timer target is crossed before software reads the mode register
- **THEN** `EQUF` reads set on that access and clears afterward

#### Scenario: Overflow flag visible on first read

- **WHEN** a counter passes `0xFFFF` before software reads the mode register
- **THEN** `OVFF` reads set on that access and clears afterward

#### Scenario: Prescaler and dotclock remainders survive reads

- **WHEN** a prescaled or dotclock timer is read and later read again
- **THEN** the fractional tick remainder is preserved, so no tick is lost or duplicated across reads

#### Scenario: Gated channel stays stopped

- **WHEN** a timer is gated off by its synchronization mode and software reads it after elapsed cycles
- **THEN** its counter reflects only the ticks permitted by the gate

### Requirement: Timer events are serviced at their scheduled cycle

Under the scheduled run, the next timer deadline SHALL be the earliest future
cycle at which a channel reaches its target or overflows, or a gating or
hblank-source transition occurs. The scheduler SHALL stop at that deadline
(within block granularity), so compare/overflow flags, `INTF`, and timer
interrupts are produced at the event cycle rather than at a fixed 768-cycle
batch boundary.

#### Scenario: Compare interrupt timing

- **WHEN** a timer with `CMP` enabled is due to reach its target inside the scheduled run
- **THEN** the interrupt request is raised at the block boundary after the target cycle

#### Scenario: Overflow interrupt timing

- **WHEN** a timer with `OVFL` enabled is due to reach `0xFFFF` inside the scheduled run
- **THEN** the interrupt request is raised at the block boundary after the overflow cycle

#### Scenario: Hblank-sourced timer

- **WHEN** Timer1 uses the hblank source while the scheduled run advances the GPU
- **THEN** Timer1 receives each crossed hblank at the scanline it occurred and its compare events are scheduled from that count

#### Scenario: No wake when no timer event is due

- **WHEN** all timers are free-running and their next compare and overflow are farther away than the run budget
- **THEN** no timer deadline stops the scheduled run
