# Spec Delta

## MODIFIED Requirements

### Requirement: Window mirrors the guest address map

The window SHALL reserve the 32-bit guest address space and map main RAM,
including the configured RAM mirror window, and BIOS ROM, including the DEV2
mirror when enabled, at their KUSEG, KSEG0, and KSEG1 guest virtual addresses.
The scratchpad, I/O, expansion regions, the KUSEG hole, and KSEG2 SHALL NOT be
mapped; accesses to them SHALL fault rather than alias another region.

#### Scenario: RAM aliases

- **WHEN** the same RAM byte is accessed through KUSEG, KSEG0, and KSEG1 window addresses
- **THEN** all three accesses observe the same value

#### Scenario: Guest virtual address offset

- **WHEN** a mapped RAM or BIOS byte is addressed through the window at guest virtual address X
- **THEN** it is accessed at host offset X from the window base

#### Scenario: KUSEG hole

- **WHEN** the window is accessed at `0x20000000`, `0x40000000`, or `0x60000000`
- **THEN** the access faults

#### Scenario: KSEG2

- **WHEN** the window is accessed at `0xC0000000` or another KSEG2 address
- **THEN** the access faults and the cache-control word at `FFFE0130h` remains on the checked path

#### Scenario: KSEG1 scratch

- **WHEN** the window is accessed at the KSEG1 scratchpad alias `0xBF800000`
- **THEN** the access faults

#### Scenario: Scratchpad access

- **WHEN** an access targets the scratchpad through KUSEG, KSEG0, or KSEG1
- **THEN** the window faults and the checked path applies the one-cycle data cost

#### Scenario: Scratchpad tail

- **WHEN** an access targets the 3 KiB after the 1 KiB scratchpad
- **THEN** the window faults and the checked path rejects the access without exposing the tail
