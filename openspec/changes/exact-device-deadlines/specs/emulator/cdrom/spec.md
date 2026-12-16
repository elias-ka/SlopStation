## ADDED Requirements

### Requirement: CD-ROM timing events are serviced at their scheduled cycle

Under the scheduled run, the CD-ROM next deadline SHALL be the earliest
nonzero command-pickup, response-promotion, interrupt-spacing, seek, or sector
timer, or a state transition that makes queued work runnable. The scheduler
SHALL stop at that cycle (within block granularity), and each timer SHALL be
advanced by the exact elapsed cycles when serviced or when software accesses
the controller.

#### Scenario: Command pickup expires on schedule

- **WHEN** a command's pickup timer expires inside a scheduled run
- **THEN** the response cause becomes visible at the expiry cycle, not at a later fixed batch boundary

#### Scenario: Sector delivery follows the sector period

- **WHEN** a read is active under the scheduled run
- **THEN** consecutive data-ready causes remain exactly one sector period apart at single or double speed

#### Scenario: Seek completes on its timer

- **WHEN** a seek timer expires inside a scheduled run
- **THEN** the seek completes at that cycle and status stops reporting seeking

#### Scenario: Register read reflects elapsed timers

- **WHEN** software reads a CD-ROM register after idle cycles with no scheduler service
- **THEN** timers that expired in between are applied before the value is returned

#### Scenario: Clearing a cause promotes queued work

- **WHEN** software clears the visible cause while a response or command is waiting
- **THEN** the cleared state is serviced immediately, and any queued cause still waits for its interrupt spacing or promotion timer

#### Scenario: No wake while the drive is idle

- **WHEN** all CD-ROM timers have expired, no seek or sector delivery is active, and no queued work can become visible
- **THEN** the CD-ROM contributes no scheduled-run deadline
