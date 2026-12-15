# platform/guest-window Specification

## Purpose

Provides a per-machine host mapping of the PS1 guest address space so generated
code can access RAM and ROM directly, recover guest addresses from faults, and
fall back to the checked bus path when the host cannot provide the mapping.

## Requirements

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

### Requirement: Window and bus share backing storage

The window SHALL be coherent with the bus page tables: a write through the window
SHALL be visible through a bus alias, and a write through the bus SHALL be
visible through the window, including the RAM and BIOS mirrors.

#### Scenario: Window write, bus read

- **WHEN** the window writes a RAM value and the bus reads the same physical byte through an alias
- **THEN** the bus read observes the written value

#### Scenario: Bus write, window read

- **WHEN** the bus writes a RAM value and the window reads the same physical byte through an alias
- **THEN** the window read observes the written value

#### Scenario: RAM mirror

- **WHEN** software changes the DRAM_CTRL mirror window
- **THEN** both the bus and the window expose the same aliases and guard the same out-of-window addresses

### Requirement: Window lifetime is per machine

The window SHALL be created for each machine, released before that machine's
arena is destroyed, and SHALL NOT leak views, handles, or reservations across
machine creation and destruction.

#### Scenario: Normal destruction

- **WHEN** a machine with a window is destroyed
- **THEN** its views, section or file handles, and address reservation are released

#### Scenario: Many machines

- **WHEN** a test process creates and destroys many machines
- **THEN** window resources do not accumulate without bound

#### Scenario: Creation failure

- **WHEN** the window cannot be created
- **THEN** the machine still runs with the checked bus path and no window

#### Scenario: Reservation fully released on Windows

- **WHEN** a machine with a window is destroyed on Windows
- **THEN** no part of its address reservation remains reserved after destruction, including placeholder fragments left between mapped views

### Requirement: Window follows mirror configuration

The window SHALL rebuild its RAM and BIOS views when `DRAM_CTRL` or the DEV2
window changes, and SHALL guard addresses outside the active mirror windows.

#### Scenario: Shrinking the RAM window

- **WHEN** software selects a smaller RAM mirror window
- **THEN** addresses that were RAM aliases above the new size fault through the window

#### Scenario: BIOS mirror toggle

- **WHEN** software enables or disables the DEV2 BIOS mirror
- **THEN** the window serves exactly the mirrored range that the bus serves

### Requirement: Window falls back when unavailable

When the host page size is greater than 4 KiB, the required operating-system
mapping API is unavailable, or mapping fails, the machine SHALL run with the
checked bus path and no window.

#### Scenario: Large host page

- **WHEN** the host page size is greater than 4 KiB
- **THEN** no window is created and the checked path is used

#### Scenario: Older host API

- **WHEN** the required placeholder or shared-view API is unavailable
- **THEN** no window is created and the checked path is used

#### Scenario: Mapping failure

- **WHEN** any step of reservation, backing, or view mapping fails
- **THEN** the partially created resources are released, no window is reported, and the checked path is used

### Requirement: Window preserves read-only and fault behavior

BIOS views SHALL be read-only. Writes to BIOS, accesses to I/O, and accesses to
unmapped regions SHALL fault through the window so the checked path can apply the
documented behavior.

#### Scenario: BIOS write

- **WHEN** a generated store targets a BIOS window address
- **THEN** the window faults and the checked path discards the write without modifying BIOS

#### Scenario: I/O access

- **WHEN** a generated access targets an I/O register address
- **THEN** the window faults and the checked path dispatches the access to the owning device

#### Scenario: Unmapped access

- **WHEN** a generated access targets an unmapped guest address
- **THEN** the window faults and the checked path raises the documented bus error
