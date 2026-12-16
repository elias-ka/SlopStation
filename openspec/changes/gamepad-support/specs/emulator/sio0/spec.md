# Spec Delta

## MODIFIED Requirements

### Requirement: A digital controller answers in slot 1

A DualShock-class controller SHALL accept address `01h`. It SHALL boot in
digital mode and answer command `42h` with `41h`, `5Ah`, the low button byte,
and the high button byte, then stop asserting `/ACK`. A device that does not
match the address SHALL NOT answer.

#### Scenario: Standard poll

- **WHEN** software polls `01h`, `42h`, and three following bytes while the controller is in digital mode
- **THEN** it receives `41h`, `5Ah`, and a two-byte button halfword

#### Scenario: No controller in the port

- **WHEN** software polls an address with no matching device
- **THEN** the transfer produces no `/ACK` and the firmware observes a timeout

### Requirement: Host input is sampled once per poll

The emulator SHALL sample the host controller state for the addressed port once
per accepted controller address and SHALL use that sample for every button and
analog byte of the resulting poll. Each port SHALL sample its own host input.
A press SHALL read as a zero bit in the button halfword.

#### Scenario: Consistent button bytes

- **WHEN** the host changes button state while a poll is in progress
- **THEN** the poll returns the state sampled at its address byte

#### Scenario: Consistent analog bytes

- **WHEN** the host moves a stick while an analog poll is in progress
- **THEN** every analog byte of that poll comes from the sample taken at its address byte

#### Scenario: Pressed button

- **WHEN** the host holds a controller button during a poll
- **THEN** the corresponding bit in the returned halfword is zero

#### Scenario: Ports sample independently

- **WHEN** software polls port 1 and then port 2 with different host controls held
- **THEN** each poll returns the controls sampled for its own port

## ADDED Requirements

### Requirement: Configuration commands let software detect and configure a DualShock

The controller SHALL enter configuration mode when software sends `43h` with
`01h`, reply with ID `F3h 5Ah`, and exit when software sends `43h` with `00h`.
In configuration mode it SHALL answer the capability queries `45h`, `46h`,
`47h`, `4Ch`, and `4Bh` with data for a two-mode, two-actuator PlayStation
analog pad, and `4Dh` SHALL store the actuator alignment and return the
previous one. Unsupported configuration commands SHALL answer with zero bytes.

#### Scenario: libpad capability probe

- **WHEN** software enters configuration mode and queries model, modes, actuators, and combinations
- **THEN** it sees two modes, two motors (small on/off and large one-byte speed), and one two-motor combination

#### Scenario: Configuration mode identity

- **WHEN** the controller is in configuration mode
- **THEN** its reply ID bytes are `F3h 5Ah`

#### Scenario: Exiting configuration mode restores normal replies

- **WHEN** software sends `43h` with `00h` from configuration mode
- **THEN** subsequent polls use the normal digital or analog reply format

### Requirement: Software can switch controller mode and lock it

Command `44h` SHALL switch the controller between digital mode (mode `00h`,
ID `41h`) and analog mode (mode `01h`, ID `73h`). A lock byte of `03h` or
higher SHALL prevent the host Analog request from changing the mode until a
later `44h` unlocks it or the controller is reset.

#### Scenario: Software enters analog mode

- **WHEN** software sends `44h` selecting mode `01h` from configuration mode
- **THEN** later polls identify the pad as `73h` and include analog input bytes

#### Scenario: Software returns to digital mode

- **WHEN** software sends `44h` selecting mode `00h`
- **THEN** later polls identify the pad as `41h` and end after the two button bytes

#### Scenario: Locked mode ignores the Analog request

- **WHEN** software sends `44h` with lock `03h` and the host requests Analog
- **THEN** the controller keeps its current mode until it is unlocked or reset

### Requirement: Analog mode reports four ADC bytes

In analog mode, command `42h` SHALL reply with `73h`, `5Ah`, the two button
bytes, the right stick X/Y bytes, and the left stick X/Y bytes, in that order.
Digital mode SHALL omit the ADC bytes. Configuration-mode `42h` SHALL always
include the button and analog bytes even while the controller is in digital
mode.

#### Scenario: Analog poll

- **WHEN** software polls `01h 42h ...` while the controller is in analog mode
- **THEN** it receives `73h 5Ah`, both button bytes, and four stick bytes in right-X, right-Y, left-X, left-Y order

#### Scenario: Digital poll length

- **WHEN** software polls `01h 42h ...` while the controller is in digital mode
- **THEN** the transfer stops acknowledging after the two button bytes

#### Scenario: Configuration-mode read forces analog data

- **WHEN** software issues `42h` in configuration mode while the pad is otherwise in digital mode
- **THEN** the reply contains the four stick bytes after the button bytes

### Requirement: Host Analog requests change the controller mode once

A host Analog request SHALL be latched with the poll's sampled pad state and
SHALL switch the controller between digital and analog mode when it is
unlocked and not in configuration mode. A request made while locked SHALL be
consumed without changing the mode. The first host sample after controller
reset SHALL NOT be treated as a request.

#### Scenario: Host switches an unlocked controller

- **WHEN** the controller is booted in digital mode and the host's Analog request changes
- **THEN** the next poll observes the controller switch to analog mode once and later polls keep the new mode

#### Scenario: Rejected request does not fire later

- **WHEN** the host requests Analog while the controller is locked and the controller is later unlocked
- **THEN** the mode changes only on a new request, not from the earlier rejected one

### Requirement: Rumble output follows guest motor commands

The emulator SHALL decode guest motor control bytes and publish per-port motor
output to the host. Before an actuator map is programmed, the legacy
single-motor pattern SHALL control the small motor on or off. After `4Dh`
maps actuators, the mapped read-command bytes SHALL control the small motor
(on/off) and large motor (speed). Reset, unmapping, and zero motor bytes SHALL
report both motors off.

#### Scenario: Legacy rumble pattern

- **WHEN** software sends the legacy single-motor on pattern in a normal read command without programming an actuator map
- **THEN** the host output reports the small motor on

#### Scenario: Two-motor actuator map

- **WHEN** software maps the small motor and large motor and then sends a non-zero large-motor speed with the small motor on
- **THEN** the host output reports the large motor value and the small motor on

#### Scenario: Motors stop

- **WHEN** software sends zero motor values or unmaps the actuators
- **THEN** the host output reports both motors off

#### Scenario: Reset stops rumble

- **WHEN** the controller is reset while either motor is running
- **THEN** the host output reports both motors off

### Requirement: Reset returns the controller to its digital power-on state

A controller reset SHALL return the pad to digital mode, unlocked and out of
configuration mode, with the legacy actuator map and both motors off, while
leaving the controller present in its port.

#### Scenario: Reset during analog play

- **WHEN** the controller is in locked analog mode and rumbling and the port is reset
- **THEN** it answers as `41h` digital mode, accepts a host Analog request, and reports no rumble

### Requirement: Session launch populates both controller ports

A machine launched by a frontend SHALL have a controller populated in both
SIO0 ports so two-player software can poll port 1 and port 2 without a device
being inserted at runtime.

#### Scenario: Both ports answer

- **WHEN** a launched session polls address `01h` on port 1 and again on port 2
- **THEN** each port returns its own controller's reply

#### Scenario: Empty port remains possible for configuration

- **WHEN** a machine is configured with a port left empty
- **THEN** polling that port still returns `FFh` with no `/ACK`
