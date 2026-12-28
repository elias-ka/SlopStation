# Spec Delta

## MODIFIED Requirements

### Requirement: Reset restores the port to its power-on state

Writing CTRL with bit 6 set SHALL abort any transfer, empty the receive latch,
clear the sticky interrupt and error flags, and make MODE, CTRL, and BAUD read
as zero until software programs them again. The reset is local to the SIO0
port: it SHALL reset packet framing and card protocol state but SHALL NOT
reset an attached controller's configuration mode, analog/digital mode, lock,
actuator mapping, or rumble state.

#### Scenario: Registers read zero after reset

- **WHEN** software writes CTRL bit 6 and reads MODE, CTRL, and BAUD
- **THEN** all three read zero

#### Scenario: Transfers require reprogramming

- **WHEN** software writes DR after a reset without setting CTRL bit 0
- **THEN** no transfer starts

#### Scenario: Controller state survives port reset

- **WHEN** the controller is in configuration/analog mode with a programmed
  actuator map and software writes CTRL bit 6
- **THEN** the port registers reset, but the next address byte still returns
  the configuration-mode ID `F3h` and the controller keeps its mode, lock, and
  actuator state

### Requirement: Reset returns the controller to its digital power-on state

A controller reset to its power-on state SHALL return the pad to digital mode,
unlocked and out of configuration mode, with the legacy actuator map and both
motors off, while leaving the controller present in its port. This reset is
performed by machine power/reset, not by an SIO0 CTRL bit 6 port reset.

#### Scenario: Reset during analog play

- **WHEN** the controller is in locked analog mode and rumbling and the
  machine is reset
- **THEN** it answers as `41h` digital mode, accepts a host Analog request, and
  reports no rumble
