# emulator/sio0 Specification

## Purpose

Defines the SIO0 serial port used by the controller and memory card sockets: its
register block, deferred byte transfers, `/ACK` and interrupt reporting, port
selection, and the digital controller protocol.

## Requirements

### Requirement: SIO0 registers are memory-mapped

The emulator SHALL expose SIO0 data at `0x1F801040`, status at `0x1F801044`,
mode at `0x1F801048`, control at `0x1F80104A`, and baud rate at `0x1F80104E`.
Software SHALL be able to read back the written mode, control, and baud
registers, and unused SIO0 offsets SHALL have no side effects.

#### Scenario: Register round trip

- **WHEN** software writes MODE, CTRL, and BAUD and reads them back
- **THEN** each register returns the value written

#### Scenario: Byte access to the data register

- **WHEN** software stores or loads the data register with an 8-bit access
- **THEN** the access reaches the SIO0 transfer engine as a single data byte

### Requirement: Byte transfers exchange in the service pass

Writing DR SHALL exchange the byte with the addressed device in the same service
pass. The device reply SHALL be readable immediately from DR; no baud-rate delay
applies. Reading STAT SHALL NOT repeat or complete the exchange, and an `I_STAT`
acknowledge SHALL NOT change device state.

#### Scenario: Response is immediate

- **WHEN** software writes an address byte and reads DR
- **THEN** the reply is already available

#### Scenario: Baud rate does not gate the exchange

- **WHEN** software writes DR with any BAUD value
- **THEN** the reply is available without waiting for a programmed transfer window

#### Scenario: Status read does not repeat the exchange

- **WHEN** software reads STAT between two DR writes
- **THEN** the device state advances only on the DR writes

#### Scenario: Reply is immediate but the request is not

- **WHEN** software writes an address byte and reads DR
- **THEN** the reply is already available, and interrupt source 7 is not
  requested until the controller transfer window has elapsed

### Requirement: A device reply drives /ACK until it is read or acknowledged

The emulator SHALL report the device's `/ACK` in STAT bit 7. Reading STAT SHALL
clear that latch. A reply that does not assert `/ACK` SHALL end the packet and
release the selected device.

#### Scenario: ACK after a matching address

- **WHEN** a device matches the address byte and expects another byte
- **THEN** STAT bit 7 reads one

#### Scenario: Status read clears the latch

- **WHEN** software reads STAT after a device asserted `/ACK`
- **THEN** the next STAT read shows bit 7 clear unless a new reply asserted it

#### Scenario: Final byte releases the device

- **WHEN** a device sends the last byte of a packet
- **THEN** it does not assert `/ACK` and the next address byte starts a new packet

### Requirement: The controller request follows the controller transfer window

When a device asserts `/ACK`, the emulator SHALL start a controller request
window of `SIO0_TRANSFER_CYCLES` (about 1500 cycles) counted from the DR write.
The request SHALL be raised only after the window elapses and SHALL remain
asserted until software writes CTRL bit 4 or resets the port.

#### Scenario: Request after the transfer window

- **WHEN** a device acknowledges a byte
- **THEN** interrupt source 7 is not requested until about 1500 cycles after
  the DR write, and is requested once the window elapses

#### Scenario: Stale acknowledge does not cancel the request

- **WHEN** software writes CTRL bit 4 or clears `I_STAT` bit 7 about 400 cycles
  after the byte, before the window elapses
- **THEN** the request still arrives when the window elapses

#### Scenario: Request is sticky

- **WHEN** software clears `I_STAT` bit 7 without writing CTRL bit 4
- **THEN** the request returns on a later service pass

#### Scenario: CTRL bit 4 clears it

- **WHEN** software writes CTRL bit 4
- **THEN** the request and STAT bit 9 clear

#### Scenario: Each acknowledged byte starts a window

- **WHEN** a later byte asserts `/ACK`
- **THEN** a new window starts and the request is raised again after it
  elapses; a final byte that does not assert `/ACK` starts no window

### Requirement: Port select and /CS frame each transaction

CTRL bit 13 SHALL select the addressed controller port. CTRL bit 1 SHALL assert
`/CS`, and a falling edge of `/CS` SHALL reset the addressed device's packet so
the next received byte is treated as a device address.

#### Scenario: Consecutive polls start clean

- **WHEN** software asserts `/CS`, completes a poll, releases `/CS`, and asserts it again
- **THEN** the next byte is interpreted as an address byte

#### Scenario: Port isolation

- **WHEN** software selects port 2 and transfers bytes
- **THEN** devices in port 1 do not respond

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

### Requirement: Status reports transmit readiness and receive data

STAT bit 0 and bit 2 SHALL read one when the port can accept another byte, and
STAT bit 1 SHALL read one while a received byte is waiting. Reading DR SHALL
return that byte and clear bit 1.

#### Scenario: Received byte available

- **WHEN** a transfer has completed and software reads STAT
- **THEN** bit 1 is set

#### Scenario: Data register drains the byte

- **WHEN** software reads DR while a byte is waiting
- **THEN** the byte is returned and the next STAT read shows bit 1 clear

### Requirement: Both controller ports are populated independently

The machine SHALL allow each of the two SIO0 ports to hold a controller and a
memory card independently. A port with no device SHALL return `FFh` with no
`/ACK` for every byte of a poll. A device in port 2 SHALL answer when CTRL bit
13 selects that port.

#### Scenario: Controller in port 2

- **WHEN** software selects port 2 and polls address `01h`
- **THEN** the port-2 controller returns `41h`, `5Ah`, and the two button bytes

#### Scenario: Empty port

- **WHEN** software polls a port with no device
- **THEN** every byte returns `FFh`, no `/ACK` is asserted, and the firmware sees a timeout

#### Scenario: Card in port 2

- **WHEN** software selects port 2 and sends address `81h`
- **THEN** the port-2 card asserts `/ACK` and accepts a command byte

#### Scenario: Independent devices

- **WHEN** port 1 holds a controller and port 2 holds a card
- **THEN** a port-1 poll reaches only the controller and a port-2 poll with `81h` reaches only the card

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

A controller reset to its power-on state SHALL return the pad to digital mode,
unlocked and out of configuration mode, with the legacy actuator map and both
motors off, while leaving the controller present in its port. This reset is
performed by machine power/reset, not by an SIO0 CTRL bit 6 port reset.

#### Scenario: Reset during analog play

- **WHEN** the controller is in locked analog mode and rumbling and the
  machine is reset
- **THEN** it answers as `41h` digital mode, accepts a host Analog request, and
  reports no rumble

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
