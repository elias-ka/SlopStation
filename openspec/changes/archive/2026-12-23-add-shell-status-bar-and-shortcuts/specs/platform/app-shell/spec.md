# Spec Delta

## ADDED Requirements

### Requirement: Window shortcuts adjust presentation live

The shell SHALL accept `F11` in every state to toggle fullscreen like the
Fullscreen setting, applying immediately and persisting the choice. `Ctrl +`
and `Ctrl -` (including keypad plus/minus) SHALL resize the window to the next
or previous whole multiple of the current base image within 1x through the
display's fit limit, applying immediately as a one-shot window-size request
without being stored as a setting. Shortcut keys SHALL NOT produce emulated
controller input.

#### Scenario: F11 toggles fullscreen

- **WHEN** the user presses `F11` while the launcher or a game is visible
  - **THEN** the window toggles fullscreen immediately and the persisted
    Fullscreen setting matches the new state

#### Scenario: Ctrl + and Ctrl - resize in whole multiples

- **WHEN** the window currently shows 2x and the user presses `Ctrl +`
  - **THEN** the window resizes to 3x of the current base image immediately

#### Scenario: Stepping clamps at the display fit and 1x

- **WHEN** the window is already at the largest whole multiple that fits the
  display and the user presses `Ctrl +`
  - **THEN** the window size does not change

#### Scenario: Window shortcut does not persist a scale setting

- **WHEN** the user resizes with `Ctrl +` and then changes an unrelated setting
  - **THEN** the window stays at the chosen size and does not resize again

### Requirement: Bottom status bar shows readouts and audio controls

The window SHALL show a bottom status bar in the launcher and while a game runs
or is paused, displaying live fps, frame time in ms/frame, and audio queue depth
in ms. The bar SHALL include a Mute/Unmute button and a volume slider; toggling
mute SHALL apply immediately, moving the slider SHALL apply live, and both SHALL
persist through the existing audio settings path.

#### Scenario: Readouts are visible

- **WHEN** the launcher or a running game is displayed
- **THEN** the bottom status bar shows the current fps, ms/frame, and audio ms

#### Scenario: Mute button applies live

- **WHEN** the user clicks the status bar's Mute/Unmute button
- **THEN** audio is muted or restored immediately and the choice is saved

#### Scenario: Volume slider applies live

- **WHEN** the user adjusts the status bar volume slider while a game runs
- **THEN** the output volume changes immediately and the new value is saved

#### Scenario: Window title has no frame readout

- **WHEN** a game runs and reaches its first frames
- **THEN** the window title contains only the version and game title, while the
  status bar shows fps, ms/frame, and audio ms

## REMOVED Requirements

### Requirement: The running window title carries the version

**Reason**: Frame stats move to the always-visible bottom status bar, so the
window title no longer carries an optional readout.

**Migration**: Use the status bar for fps, frame time, and audio queue depth;
`--stats` and `[video] stats` are removed.

## ADDED Requirements

### Requirement: The window title carries only version and game title

While a game runs, the window title SHALL be
`SlopStation <version> | <game title>`. Returning to the launcher SHALL restore
the title `SlopStation <version>`. The title SHALL NOT include any frame,
frame-time, or audio readout.

#### Scenario: A running game shows the version first

- **WHEN** a disc boots
- **THEN** the window title starts with `SlopStation <version>` followed by the
  game title

#### Scenario: Returning to the launcher drops the game title

- **WHEN** the user returns to the launcher
- **THEN** the window title is `SlopStation <version>` again

#### Scenario: The title stays free of performance stats

- **WHEN** a game is producing frames
- **THEN** the window title contains no fps, ms/frame, or audio readout
