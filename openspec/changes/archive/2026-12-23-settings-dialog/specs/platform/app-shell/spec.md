# Spec Delta

## ADDED Requirements

### Requirement: Settings open as a dialog with category navigation

The `SlopStation` menu SHALL offer a `Settings...` command that opens a modal
Settings dialog. The dialog SHALL list the `Video`, `Audio`, `Emulation`,
`Memory Cards`, and `Controllers` categories on the left and SHALL show the
selected category's settings on the right in labeled rows. Switching categories
SHALL NOT change or discard settings, closing the dialog SHALL leave the
current state unchanged, and the same dialog SHALL be available in the launcher
and while a game runs.

#### Scenario: Open settings from the launcher

- **WHEN** no game is running and the user chooses `SlopStation > Settings...`
- **THEN** a modal Settings dialog opens with the categories listed on the
  left and the selected category's settings shown in rows on the right

#### Scenario: Switch categories

- **WHEN** the Settings dialog is open and the user selects `Memory Cards` on
  the left
- **THEN** the right side shows the memory-card rows for both slots and values
  edited on other categories remain intact

#### Scenario: Close the dialog

- **WHEN** the user chooses `Close`
- **THEN** the dialog closes and the launcher or running game remains in its
  previous state

#### Scenario: Settings while a game runs

- **WHEN** a game runs and the user opens the Settings dialog
- **THEN** the same categories are available and boot-time pages are marked as
  applying on the next boot

## MODIFIED Requirements

### Requirement: The menu bar reflects the application state

The window SHALL show the `SlopStation` and `Help` menus in every state, and
the `SlopStation` menu SHALL offer only the commands that apply to that state
plus the `Settings...` command that opens the Settings dialog.

#### Scenario: Launcher menus

- **WHEN** no game is running
- **THEN** the `SlopStation` menu offers media selection, Boot, Settings..., and
  Quit, and no pause or reset command

#### Scenario: Running menus

- **WHEN** a game is running
- **THEN** the `SlopStation` menu offers Pause or Resume, Reset, media
  selection, Return to Launcher, Settings..., and Quit

### Requirement: Controller settings live under Settings > Controllers

The window SHALL offer controller settings in the `Controllers` category of the
Settings dialog in the launcher and while a game runs. It SHALL show both
controller ports with the assigned controller's name or `None`, any connected
unassigned controllers, a per-port Analog control showing the pad's current
mode, and a Rumble enable control.

#### Scenario: Launcher shows controller settings

- **WHEN** the window is in the launcher and the user opens
  `SlopStation > Settings...` and selects `Controllers`
- **THEN** both ports and the available connected controllers are shown

#### Scenario: Running game shows controller settings

- **WHEN** a game runs and the user opens the Settings dialog's `Controllers`
  category
- **THEN** the same controller settings are available without pausing or
  restarting the game

#### Scenario: Connected controllers are listed

- **WHEN** two gamepads are connected
- **THEN** the section shows which gamepad is assigned to port 1 and which to
  port 2
