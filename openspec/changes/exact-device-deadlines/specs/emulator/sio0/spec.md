## ADDED Requirements

### Requirement: Controller request timing is exact under scheduled runs

Under the scheduled run, the SIO0 next deadline SHALL be the remaining
controller transfer window while one is active. The scheduler SHALL stop at
that cycle (within block granularity) so the request is raised at window
expiry, and any SIO0 register access SHALL materialize the window to the
current cycle before taking effect. Byte exchanges remain immediate on the
data-register write.

#### Scenario: Request raised at window expiry

- **WHEN** a device acknowledges a byte and the scheduled run reaches the end of `SIO0_TRANSFER_CYCLES`
- **THEN** interrupt source 7 is requested at that cycle, not at a fixed batch boundary

#### Scenario: Status read inside the window

- **WHEN** software reads status before the window elapses
- **THEN** the request is not yet raised and the remaining window is preserved

#### Scenario: Status read after a block overshoots the window

- **WHEN** software reads status in a block that crossed the window expiry before the scheduler serviced it
- **THEN** the read sees the expired-window state with the request raised

#### Scenario: Stale acknowledge does not cancel an armed window

- **WHEN** software writes CTRL bit 4 or clears the interrupt bit before the window elapses
- **THEN** the window still expires and raises the request afterward

#### Scenario: No wake without an armed window

- **WHEN** no controller transfer window is active
- **THEN** SIO0 contributes no scheduled-run deadline

#### Scenario: Subsequent byte re-arms the window

- **WHEN** a later acknowledged byte starts another window after the previous one expired
- **THEN** SIO0's next deadline is recomputed from the new window without polling
