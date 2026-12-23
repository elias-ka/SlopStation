# Spec Delta

## ADDED Requirements

### Requirement: Short keyboard taps survive snapshot quantization

The windowed host SHALL retain each mapped keyboard key-down edge in the
published port-1 pad snapshot for a bounded minimum interval even if the key is
already released before the next sample, so a tap that starts and ends between
two samples is observed by at least one controller poll. Retained edges SHALL
expire without replaying later, SHALL NOT queue repeated presses, and SHALL be
discarded when the shell captures the keyboard or when a session stops or
resets.

#### Scenario: Tap between samples is observed

- **WHEN** a mapped key is pressed and released between two published snapshots
- **THEN** the next published port-1 snapshot reports that button pressed for
  the remainder of the bounded interval, then released on a later snapshot

#### Scenario: Held key release is not delayed past the bound

- **WHEN** a mapped key has been held longer than the bounded interval and is
  then released
- **THEN** the next published snapshot reports the button released

#### Scenario: Shell capture does not leak into the game

- **WHEN** the shell has keyboard capture and a mapped key is pressed and
  released
- **THEN** port 1 stays released while capture is active and no retained press
  appears after capture ends

#### Scenario: Session stop or reset drops retained presses

- **WHEN** a session stops, pauses, or resets while a retained press is pending
- **THEN** no retained press appears after the session stops or when a later
  session starts
