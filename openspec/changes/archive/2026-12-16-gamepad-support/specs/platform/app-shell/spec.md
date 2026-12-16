# Spec Delta

## ADDED Requirements

### Requirement: Controller settings live under Settings > Controllers

The window SHALL offer a `Settings > Controllers` section in the launcher and
while a game runs. It SHALL show both controller ports with the assigned
controller's name or `None`, any connected unassigned controllers, a per-port
Analog control showing the pad's current mode, and a Rumble enable control.

#### Scenario: Launcher shows controller settings

- **WHEN** the window is in the launcher and the user opens `Settings > Controllers`
- **THEN** both ports and the available connected controllers are shown

#### Scenario: Running game shows controller settings

- **WHEN** a game runs and the user opens `Settings > Controllers`
- **THEN** the same controller settings are available without pausing or restarting the game

#### Scenario: Connected controllers are listed

- **WHEN** two gamepads are connected
- **THEN** the section shows which gamepad is assigned to port 1 and which to port 2

### Requirement: Controller port assignment applies live and persists

Choosing or swapping which connected controller drives a port SHALL take
effect without restarting the game and SHALL be stored in `slopstation.ini`
beside the executable. A later run SHALL restore a saved controller to its
saved port when that controller is connected. An unparseable saved assignment
SHALL fall back to automatic assignment, keep the run usable, and report the
problem.

#### Scenario: Swapping two connected controllers

- **WHEN** two controllers are connected and the user swaps the port 1 and port 2 assignments
- **THEN** subsequent polls of each port report the newly assigned controller's input

#### Scenario: Assignment survives a restart

- **WHEN** the user assigns a controller to port 2 and closes the application
- **THEN** the next run with that controller connected assigns it to port 2

#### Scenario: Damaged assignment keeps the run usable

- **WHEN** `slopstation.ini` contains an unparseable controller assignment
- **THEN** the default automatic assignment is used, the run continues, and the problem is reported

### Requirement: Controller controls apply immediately

The per-port Analog control SHALL request the pad's Analog button immediately
while a game runs, and the Rumble control SHALL stop or allow rumble
immediately. The Rumble setting SHALL persist across runs; the Analog mode
itself SHALL reset to digital at the next boot like a power-on pad.

#### Scenario: Analog control while playing

- **WHEN** a game runs in digital mode and the user requests Analog for that port
- **THEN** the pad switches mode without restarting the game

#### Scenario: Disabling rumble takes effect live

- **WHEN** a game is rumbling and the user disables Rumble
- **THEN** the controller stops rumbling immediately and later boots keep rumble disabled

#### Scenario: Next boot starts digital

- **WHEN** a pad was switched to analog mode and the user resets the game or returns to the launcher
- **THEN** the next boot starts with the pad in digital mode
