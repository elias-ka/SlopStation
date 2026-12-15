# Spec Delta

## MODIFIED Requirements

### Requirement: Fastmem accesses match checked accesses

An access performed through the guest window SHALL return or store the same
value and consume the same cycles as the checked bus path, including RAM
mirrors, BIOS reads, scratchpad accesses, alignment faults, and load-delay
behavior. A direct access that cannot complete through the window SHALL take
the checked path and leave the block with pc, registers, pending loads, and
cycles exactly as the block interpreter.

#### Scenario: RAM load and store

- **WHEN** a generated RAM load or store runs through the window
- **THEN** the value or memory effect and the consumed cycles match the checked path

#### Scenario: RAM mirror alias

- **WHEN** the same physical RAM byte is accessed through a mirror alias
- **THEN** the window and the checked path observe the same value

#### Scenario: BIOS read

- **WHEN** a generated read targets BIOS ROM
- **THEN** the value matches the checked path and the consumed cycles include the documented ROM cost

#### Scenario: Scratchpad access

- **WHEN** a generated access targets the scratchpad through a valid alias
- **THEN** the value or memory effect and the one-cycle data cost match the checked path

#### Scenario: Misaligned access

- **WHEN** a generated access is misaligned for its width
- **THEN** it faults and raises the documented address exception rather than performing a host access

#### Scenario: Isolated cache mode

- **WHEN** COP0 `SR.IsC` is set and a generated memory access executes
- **THEN** the access observes the isolated i-cache behavior and matches the checked path's value or memory effect and cycles

#### Scenario: Device or unmapped access

- **WHEN** a generated access targets I/O or an unmapped address that is not directly accessible through the window
- **THEN** it completes exactly once through the checked path and the block stops with the architectural state and cycles of the block interpreter

### Requirement: A fastmem fault preserves the guest access

A window fault on a generated access SHALL patch that callsite to a checked slow
path, resume the same guest instruction, and complete exactly one access. The
fault SHALL NOT skip, duplicate, or partially apply the instruction.

#### Scenario: First I/O access

- **WHEN** a generated access first targets an I/O register
- **THEN** it faults once, the callsite is patched, subsequent executions use the checked path, and the value and cycles match the interpreter

#### Scenario: First scratchpad access

- **WHEN** a generated access first targets the scratchpad
- **THEN** it faults once, the callsite is patched, and subsequent executions use the checked path with the documented one-cycle cost and range checks

#### Scenario: Unmapped or KSEG2 access

- **WHEN** a generated access targets an unmapped address or KSEG2
- **THEN** the checked path raises the documented bus error and the host does not terminate

#### Scenario: BIOS write

- **WHEN** a generated store targets BIOS
- **THEN** the checked path discards the write without modifying BIOS

#### Scenario: Single application

- **WHEN** a faulting store is resumed through the slow path
- **THEN** the store is applied exactly once and no earlier partial effect remains
