# emulator/timers Specification

## Purpose

Defines the three PlayStation root counters: their memory-mapped registers,
clocking, compare and overflow behavior, flags, and interrupt requests.

## Requirements

### Requirement: Timer registers are memory-mapped

The machine SHALL expose three 16-bit timers at `0x1F801100 + 0x10*N` for
`N=0..2`, with a counter at offset 0, a mode register at offset 4, and a target
register at offset 8. Software reads SHALL return the current register values.

#### Scenario: Counter readback
- **WHEN** software writes a counter value and reads it back
- **THEN** the written value is returned

#### Scenario: Target readback
- **WHEN** software writes a target value and reads it back
- **THEN** the written value is returned

#### Scenario: Mode readback
- **WHEN** software writes a mode value and reads it back
- **THEN** the mode bits are returned together with the current flag bits

### Requirement: Timers count from the system clock

Each timer SHALL increment from its selected clock source: the system clock by
default, Timer1's hblank signal when `EXTC` is set, Timer0's dotclock when
`EXTC` is set, and Timer2's system clock divided by eight when `PSCL` is set.

#### Scenario: Free-run counter advances
- **WHEN** a timer is left free-running in system-clock mode
- **THEN** its counter increases as emulated time advances

#### Scenario: Timer2 prescaler
- **WHEN** Timer2 has the prescaler bit set
- **THEN** its counter advances once for every eight system-clock cycles

#### Scenario: Timer1 hblank source
- **WHEN** Timer1 has `EXTC` set and the GPU completes a scanline
- **THEN** the Timer1 counter advances by one

#### Scenario: Timer0 dotclock source
- **WHEN** Timer0 has `EXTC` set
- **THEN** its counter advances from the GPU dotclock rather than the system clock

### Requirement: Target compare resets or flags the counter

When `ZRET` is set, reaching the target SHALL reset the counter to zero. When
`ZRET` is clear, the counter SHALL continue past the target and wrap at
`0xFFFF`. Reaching the target SHALL set `EQUF`, reaching `0xFFFF` SHALL set
`OVFF`, and reading the mode register SHALL clear both flags.

#### Scenario: Reset on target
- **WHEN** `ZRET` is set and the counter reaches the target
- **THEN** the counter returns to zero

#### Scenario: Free run past target
- **WHEN** `ZRET` is clear and the counter passes the target
- **THEN** the counter keeps counting until `0xFFFF` and wraps

#### Scenario: Flags clear on mode read
- **WHEN** `EQUF` or `OVFF` is set and software reads the mode register
- **THEN** the returned value reports the flag and the flag then clears

### Requirement: Timer interrupts follow the enabled conditions

A timer SHALL request its interrupt source (sources 4, 5, and 6 for timers 0,
1, and 2) when `CMP` or `OVFL` is enabled and the corresponding condition
occurs. One-shot mode SHALL suppress later requests until a mode write;
repeat mode SHALL allow them. Pulse mode SHALL request briefly; toggle mode
SHALL request on the `INTF` one-to-zero transition.

#### Scenario: Target interrupt
- **WHEN** `CMP` is enabled and the counter reaches the target
- **THEN** the timer's `I_STAT` source bit is set

#### Scenario: One-shot suppression
- **WHEN** a one-shot timer has requested an interrupt and reaches the target again
- **THEN** no further request is made until the mode register is written

#### Scenario: Repeat mode
- **WHEN** `REPT` is set and the target is reached repeatedly
- **THEN** each occurrence requests the interrupt again

#### Scenario: Toggle mode
- **WHEN** `LEVL` is set and the `INTF` bit changes from one to zero
- **THEN** the timer requests the interrupt

### Requirement: Mode writes reset the counter and IRQ state

Writing the mode register SHALL latch the mode bits, reset the counter to zero,
clear the compare and overflow flags, clear the one-shot state, and set `INTF`
to one, which is the no-request state. Pulse mode SHALL keep `INTF` at one
except while a request is signalled; toggle mode SHALL invert `INTF` on each
request and request when it changes from one to zero; one-shot mode SHALL leave
`INTF` at zero after its single request.

#### Scenario: Mode write resets
- **WHEN** software writes the mode register
- **THEN** the counter reads zero and the flags and one-shot state are clear

#### Scenario: Pulse mode reads no request
- **WHEN** software writes the mode register and reads `INTF`
- **THEN** `INTF` reads one

#### Scenario: Toggle mode requests on the first compare
- **WHEN** software writes a one-shot toggle mode with the compare interrupt
  enabled and the counter reaches the target
- **THEN** the timer requests source 4 and `INTF` reads zero

#### Scenario: One-shot toggle stops after one request
- **WHEN** a one-shot toggle timer reaches the target again without a new mode
  write
- **THEN** it does not request the interrupt again

### Requirement: GATF and GATM synchronize the counters

With `GATF` set, timer 0 SHALL take synchronization events from the hblank edge
and timer 1 from the vblank edge. `GATM` value 1 SHALL reset the counter at each
event, and value 3 SHALL pause the counter until the first event and then let it
free-run. Timer 2 with `GATF` set SHALL stop at its current value for `GATM`
values 0 and 3, and SHALL free-run for values 1 and 2.

#### Scenario: Timer 0 resets at hblank
- **WHEN** timer 0 has `GATF=1` and `GATM=1` and the GPU signals hblank
- **THEN** the timer counter restarts from zero

#### Scenario: Timer 1 resets at vblank
- **WHEN** timer 1 has `GATF=1` and `GATM=1` and a field boundary is reached
- **THEN** the timer counter restarts from zero

#### Scenario: Pause until the first event
- **WHEN** timer 0 has `GATF=1` and `GATM=3` before any hblank has occurred
- **THEN** the counter does not advance, and it starts counting after the first
  hblank

#### Scenario: Timer 2 stops
- **WHEN** timer 2 has `GATF=1` and `GATM` is 0 or 3
- **THEN** its counter holds its current value while system cycles elapse

#### Scenario: Timer 2 free-runs
- **WHEN** timer 2 has `GATF=1` and `GATM` is 1 or 2
- **THEN** its counter advances with the system clock

### Requirement: Machine reset clears timer state

Creating or resetting a machine SHALL clear every timer's counter, mode, target,
and flags.

#### Scenario: Reset values
- **WHEN** a machine is created or reset
- **THEN** all timer registers read zero

### Requirement: Timer advancement is batched exactly

Advancing a timer by an interval SHALL produce the same counter, `EQUF`,
`OVFF`, `INTF`, and interrupt-line state as advancing it one tick at a time
over that interval, whatever the interval length.

The implementation SHALL NOT call the per-tick path when neither the compare
target nor the overflow point can be reached inside the interval.

#### Scenario: A free-running channel skips the tick walk
- **WHEN** a channel's counter is 100, its target is 40000, and it is advanced by 32 ticks
- **THEN** the counter becomes 132 with no flag changes, without 32 per-tick steps

#### Scenario: Compare inside the window still walks
- **WHEN** a channel's counter is 100, its target is 110, and it is advanced by 32 ticks
- **THEN** `EQUF` is set and, with `ZRET`, the counter is reset exactly as the per-tick path would

#### Scenario: Overflow inside the window still walks
- **WHEN** a channel's counter is `0xFFF0` and it is advanced by 32 ticks
- **THEN** `OVFF` is set and the counter wraps exactly as the per-tick path would

#### Scenario: An interval longer than the counter range is unchanged
- **WHEN** a channel is advanced by `0x10000` ticks or more
- **THEN** every wrap and flag transition still occurs

#### Scenario: A target equal to the counter does not match immediately
- **WHEN** a channel's counter equals its target and it is advanced by a short interval
- **THEN** no compare flag is raised, because the counter must pass the target again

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
