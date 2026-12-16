# platform/gamepad-input Specification

## Purpose

Lets the windowed application be played with one or two SDL-mapped gamepads,
including analog sticks, triggers, analog mode, and rumble, while keeping
input latency no worse than the keyboard path.

## Requirements

### Requirement: The windowed application uses supported gamepads

The windowed application SHALL initialize SDL's gamepad subsystem, enumerate
connected supported gamepads, and open up to two for play. Headless
executables SHALL NOT open gamepads or load controller mapping files.

#### Scenario: Connected gamepads are recognized

- **WHEN** one or two supported gamepads are connected and the windowed application starts
- **THEN** they appear as connected controllers assigned to controller ports

#### Scenario: Headless runs ignore gamepads

- **WHEN** the headless CLI, benchmark, or a test runner runs while a gamepad is connected
- **THEN** no gamepad device is opened and its behavior is unchanged

### Requirement: Two gamepads drive the two controller ports independently

Each connected gamepad SHALL drive at most one SIO0 controller port, with at
most one gamepad per port. Input from one gamepad SHALL NOT change the state
reported for the other port.

#### Scenario: Two players play at once

- **WHEN** two gamepads are connected and both players press buttons at the same time
- **THEN** port 1 reports the first gamepad's buttons and port 2 reports the second gamepad's buttons

#### Scenario: One pad does not leak into the other port

- **WHEN** only the gamepad assigned to port 2 is used
- **THEN** port 1 continues to report its own controller and keyboard state

#### Scenario: A third gamepad does not displace players

- **WHEN** a third supported gamepad is connected while both ports are assigned
- **THEN** it remains unassigned until the player selects it for a port

### Requirement: Keyboard input is united with port 1

Keyboard presses SHALL continue to drive port 1 and SHALL be combined with the
gamepad assigned to port 1 so either source can press a button.

#### Scenario: Keyboard and gamepad both press

- **WHEN** the keyboard holds one button and the port-1 gamepad holds another
- **THEN** both buttons are reported pressed on port 1

#### Scenario: Shell keyboard capture leaves the gamepad active

- **WHEN** the shell has captured the keyboard for a menu or path entry while a game runs
- **THEN** keyboard game input is suppressed and the assigned gamepad still drives its port

### Requirement: Hotplug fills and releases controller ports

Connecting a gamepad SHALL assign it to the first free port (or its saved port
assignment), and removing a gamepad SHALL release its port. A released port
SHALL report neutral controls until another gamepad is assigned.

#### Scenario: Second gamepad connects while a game runs

- **WHEN** port 1 is assigned and a second gamepad is connected
- **THEN** the second gamepad is assigned to port 2 without restarting the game

#### Scenario: Gamepad disconnects while held

- **WHEN** the port-1 gamepad is disconnected while its buttons or stick are held
- **THEN** port 1 reports neutral buttons and centered sticks at its next poll

#### Scenario: Gamepad reconnects

- **WHEN** a disconnected gamepad is connected again
- **THEN** it is assigned back to its saved port when that port is free, otherwise to the first free port

### Requirement: A gamecontrollerdb.txt beside the executable extends mappings

Before opening gamepads, the windowed application SHALL load
`gamecontrollerdb.txt` from the executable's directory when present using the
SDL_GameControllerDB text format. A missing file SHALL be ignored; an
unreadable or invalid file SHALL produce a warning and leave SDL's built-in
mappings usable.

#### Scenario: Mapping file adds a controller

- **WHEN** `gamecontrollerdb.txt` beside the executable contains a mapping for a connected controller not covered by built-in mappings
- **THEN** that controller is recognized as a gamepad and mapped according to the file

#### Scenario: Mapping file is absent

- **WHEN** no `gamecontrollerdb.txt` exists beside the executable
- **THEN** the application starts normally and uses SDL's built-in mappings

#### Scenario: Mapping file is unusable

- **WHEN** `gamecontrollerdb.txt` contains only malformed entries or cannot be read
- **THEN** the application reports the problem and continues with SDL's built-in mappings

### Requirement: Face, shoulder, and directional buttons map by physical position

Gamepad buttons SHALL map by physical position regardless of vendor-printed
glyphs: bottom/South to Cross, right/East to Circle, left/West to Square,
top/North to Triangle, Back to Select, Start to Start, shoulders to L1/R1,
stick clicks to L3/R3, and the directional pad to the four direction switches.
Trigger axes at or past half travel SHALL press L2/R2.

#### Scenario: Vendor swaps face glyphs

- **WHEN** a controller whose printed A/B/X/Y glyphs differ from the standard layout presses its bottom face button
- **THEN** Cross is reported pressed, and the other face buttons follow their physical positions

#### Scenario: Triggers press shoulder buttons

- **WHEN** a trigger axis is held at half travel or beyond
- **THEN** the corresponding L2 or R2 button is reported pressed and released when it returns below half travel

#### Scenario: Directional pad

- **WHEN** the directional pad is held up, right, down, or left
- **THEN** the matching direction switch is reported pressed

### Requirement: Analog sticks report DualShock ADC values

The left stick SHALL map to the left stick ADC pair and the right stick to the
right stick ADC pair, with `80h` at rest, `00h` at left/up, and `FFh` at
right/down. Values inside a deadzone around center SHALL remain `80h`, and full
deflection SHALL reach the documented extremes.

#### Scenario: Resting sticks are centered

- **WHEN** a stick is released within the deadzone
- **THEN** both of its ADC bytes read `80h`

#### Scenario: Full deflection reaches the extremes

- **WHEN** the left stick is pushed fully left and fully up
- **THEN** left X reads `00h` and left Y reads `00h`, and pushing right/down reaches `FFh`

#### Scenario: Stick ranges are scaled

- **WHEN** a stick moves from the edge of the deadzone toward full deflection
- **THEN** its ADC byte moves from `80h` to the corresponding extreme without sticking at the midpoint

### Requirement: The left stick drives directions while the pad is digital

While the emulated pad is in digital mode, left-stick deflection beyond the
deadzone SHALL also press the corresponding direction switches. In analog mode
left-stick deflection SHALL NOT alter the direction switches.

#### Scenario: Digital game played with the stick

- **WHEN** the emulated pad is in digital mode and the left stick is pushed up
- **THEN** the Up direction switch is reported pressed

#### Scenario: Analog mode leaves directions to the D-pad

- **WHEN** the emulated pad is in analog mode and the left stick is pushed up while the D-pad is released
- **THEN** the direction switches read released and the left Y ADC byte reads `00h`

### Requirement: The player can request the pad's Analog button

Each port SHALL offer an Analog request equivalent to pressing an original
analog controller's Analog button. When the emulated pad is not locked by
software, a request SHALL switch it between digital and analog mode; a locked
pad SHALL ignore the request, and the displayed mode SHALL follow the pad's
actual mode.

#### Scenario: Switching a game into analog mode

- **WHEN** a game does not request analog mode itself and the player requests Analog on its port
- **THEN** the pad starts reporting ID `73h` and analog stick replies

#### Scenario: Locked mode is respected

- **WHEN** software has locked the pad in its current mode and the player requests Analog
- **THEN** the pad's mode does not change

#### Scenario: Guest switch is reflected

- **WHEN** software switches the pad between digital and analog mode
- **THEN** the displayed Analog state follows the pad's new mode

### Requirement: Guest rumble drives the assigned gamepad motors

Per-port motor output from the emulated pad SHALL drive the assigned
gamepad's low-frequency rumble for the large motor and high-frequency rumble
for the small motor. Rumble SHALL stop on pause, return to the launcher, quit,
gamepad disconnect, or when rumble is disabled.

#### Scenario: Large and small motors run

- **WHEN** software enables rumble and drives the large motor at full strength and the small motor on
- **THEN** the assigned gamepad receives full low-frequency rumble and high-frequency rumble

#### Scenario: Motor stops when software stops it

- **WHEN** software returns both motor values to off
- **THEN** the assigned gamepad stops rumbling

#### Scenario: Rumble stops when play stops

- **WHEN** the game is paused, replaced, returned to the launcher, or the gamepad is unplugged while rumbling
- **THEN** the gamepad rumble stops immediately

### Requirement: Gamepad input adds no buffering delay

Gamepad state SHALL be read from the current controller state when the main
loop pumps events and published immediately for the worker. Gamepad input
events SHALL wake the event wait, and no input queue, replay, or dependency on
frame presentation SHALL be introduced.

#### Scenario: Press reaches the next poll

- **WHEN** a gamepad button is pressed and the event wait wakes
- **THEN** the next controller poll observes the pressed state without waiting for the wait timeout or a new presented frame

#### Scenario: Changes between polls collapse to the newest state

- **WHEN** a button is pressed and released twice between two controller polls
- **THEN** the next poll observes the newest state only and no queued repeats arrive later
