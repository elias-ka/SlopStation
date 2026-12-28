# platform/app-shell Specification

## Purpose

Defines the windowed application's game shell: the launcher shown before a game
runs, the menu commands that drive a session, the settings it remembers between
runs, and the ways media can be chosen — including dragging a disc onto the
window.

## Requirements

### Requirement: The application starts in a launcher state

The windowed application SHALL open a window in a launcher state when started
with no media path, and in that state SHALL run no emulated machine and SHALL
show the BIOS, disc, and executable it would boot.

#### Scenario: Started with no arguments

- **WHEN** the windowed application is started with no arguments
- **THEN** a window opens showing the launcher with no emulated machine running

#### Scenario: Started with a disc path

- **WHEN** the windowed application is given a disc path on the command line
- **THEN** it boots that disc without showing the launcher first

#### Scenario: Launcher window title

- **WHEN** the application is in the launcher state
- **THEN** the window title is `SlopStation <version>`

### Requirement: Booting requires a BIOS and a bootable source

The launcher SHALL refuse to boot until a BIOS path and either a disc or an
executable path are selected, and SHALL state which selection is missing.

#### Scenario: Disc without a BIOS

- **WHEN** a disc is selected and no BIOS path is set
- **THEN** the launcher reports that a BIOS is required and does not boot

#### Scenario: BIOS without media

- **WHEN** a BIOS is selected and neither a disc nor an executable is set
- **THEN** the launcher reports that a disc or executable is required

#### Scenario: Complete selection

- **WHEN** a BIOS and a disc are selected and Boot is chosen
- **THEN** the machine starts and the game picture replaces the launcher

### Requirement: Media is chosen with a system file dialog

The `Open Disc`, `Open Executable`, and `Select BIOS` commands SHALL each show
the host's file dialog restricted to the file kinds that command accepts.

#### Scenario: Disc dialog filters image files

- **WHEN** the user chooses `Open Disc`
- **THEN** the dialog accepts `.cue`, `.iso`, and raw `.bin` images

#### Scenario: Selecting a file updates the launcher

- **WHEN** the user confirms a disc in the dialog
- **THEN** the launcher shows that disc's path and offers Boot

### Requirement: Disc and executable are alternative boot sources in the launcher

Selecting a disc SHALL clear any selected executable, and selecting an
executable SHALL clear any selected disc. A host PS-EXE sideloads at the BIOS
hook and overrides the disc boot (see `emulator/disc-boot`), so only one of
the two can be the boot source the launcher starts; the combination remains
available to the launch layer through `--cd` together with `--exe`.

#### Scenario: Selecting a disc replaces the executable

- **WHEN** an executable is selected and the user selects a disc
- **THEN** the launcher shows the disc and the executable row is empty

#### Scenario: Selecting an executable replaces the disc

- **WHEN** a disc is selected and the user selects an executable
- **THEN** the launcher shows the executable and the disc row is empty

### Requirement: Attached media can be removed in the launcher

Each launcher row showing a BIOS, disc, or executable path SHALL offer a
command to remove it, returning the row to empty. A removal SHALL be stored
like a selection, so the medium is still absent on the next run.

#### Scenario: Removing the BIOS

- **WHEN** a BIOS is selected and the user removes it from the launcher
- **THEN** the BIOS row is empty, Boot is unavailable, and the next run still shows no BIOS

#### Scenario: Removing the disc or executable

- **WHEN** a disc or executable is selected and the user removes it from the launcher
- **THEN** that row is empty and the other rows are unchanged

### Requirement: Settings persist beside the executable

The application SHALL store its settings in `slopstation.ini` in the directory containing the executable, and a later run SHALL start with the stored paths, recent media, video, window geometry, audio, emulation, and memory-card settings.

#### Scenario: A path survives a restart

- **WHEN** the user selects a BIOS and closes the application
- **THEN** the next run shows that BIOS path in the launcher

#### Scenario: Recent media is listed

- **WHEN** two different discs have been booted
- **THEN** the launcher lists both under recent media

#### Scenario: A damaged file keeps the run usable

- **WHEN** `slopstation.ini` contains a key with an unparseable value
- **THEN** the default is used for that key, the run continues, and the problem is reported

#### Scenario: A window geometry survives a restart

- **WHEN** the user moves or resizes the window and closes the application
- **THEN** the next run opens the window at that position and size

#### Scenario: Presentation sync survives a restart

- **WHEN** the user disables presentation sync and closes the application
- **THEN** the next run starts with presentation sync still disabled

### Requirement: Command-line options override the settings file

Defaults SHALL be overridden by `slopstation.ini`, and `slopstation.ini` SHALL be overridden by explicit command-line options. An explicit `--scale` SHALL override saved window geometry for that run.

#### Scenario: Scale from both sources

- **WHEN** `slopstation.ini` sets a window scale of 3 and the application is given `--scale 2`
- **THEN** the window uses scale 2

#### Scenario: Settings file only

- **WHEN** `slopstation.ini` sets a window scale of 3, has no saved window geometry, and no scale option is given
- **THEN** the window opens at scale 3

#### Scenario: Command-line scale overrides saved geometry

- **WHEN** `slopstation.ini` holds saved window geometry and the application is given `--scale 2`
- **THEN** the window opens at two times the base image instead of the saved size

### Requirement: Settings apply live or at the next boot

Settings the running machine depends on SHALL be stored immediately and marked as requiring a restart; presentation settings SHALL take effect immediately. Applying a presentation setting SHALL NOT resize or move the window; a window size choice is a one-time resize, not a setting.

#### Scenario: A presentation setting is immediate

- **WHEN** the user toggles fullscreen or volume while a game runs
- **THEN** the change is visible without restarting the game

#### Scenario: A presentation sync toggle is immediate

- **WHEN** the user toggles presentation sync while a game runs
- **THEN** the change takes effect for the next presented frame without restarting the game

#### Scenario: A boot-time setting waits

- **WHEN** the user changes region, JIT, fastmem, cache, or a memory-card slot while a game runs
- **THEN** the running game is unaffected and the change applies at the next boot

### Requirement: A window size request resizes the window once

Choosing a window size, or giving `--scale` for a run, SHALL resize the window to that many whole multiples of the current base image (0 = the largest multiple that fits the primary display). The choice SHALL NOT be stored as a setting that later resizes the window again.

#### Scenario: Menu size takes effect immediately

- **WHEN** the user chooses a 3x window size while a game runs
- **THEN** the window resizes to three times the current base image without restarting the game

#### Scenario: A later settings change does not resize again

- **WHEN** the user has chosen a window size and then changes another setting such as volume
- **THEN** the window keeps the size the user left it at

#### Scenario: Dragging after a size request is kept

- **WHEN** the user drags the window to a new size after choosing a window size
- **THEN** the dragged size stands and is the size remembered for the next run

### Requirement: A game can be paused and resumed

The application SHALL pause the running machine on command, keeping its state,
and SHALL resume from the exact place it stopped.

#### Scenario: Pause stops the game

- **WHEN** the user pauses a running game
- **THEN** the picture stops advancing and no further audio is produced

#### Scenario: Resume continues

- **WHEN** the user resumes a paused game
- **THEN** emulation continues from the point where it was paused

### Requirement: A game can be reset and replaced

The application SHALL reset the running machine to power-on with the same
media, and SHALL replace the running game when different media is opened.

#### Scenario: Reset keeps the media

- **WHEN** the user chooses Reset
- **THEN** the same BIOS and disc start again from power-on

#### Scenario: Opening a disc replaces the game

- **WHEN** the user opens a different disc while a game runs
- **THEN** the current game stops and the new disc boots from power-on

#### Scenario: Returning to the launcher keeps the cards

- **WHEN** the user chooses Return to Launcher
- **THEN** memory cards are written to disk and the launcher is shown with no machine running

### Requirement: Dropping a file inserts media

The window SHALL accept a dragged file and route it by kind: a disc image
selects or replaces the disc, a BIOS image selects the BIOS, and a PS-EXE
selects the executable.

#### Scenario: Drop a disc while a game runs

- **WHEN** a `.cue` or `.iso` file is dropped on the window while a game runs
- **THEN** the running game is replaced by that disc

#### Scenario: Drop a disc in the launcher

- **WHEN** a disc image is dropped while the launcher is shown
- **THEN** the launcher's disc row is filled and the game does not start by itself

#### Scenario: Drop something unusable

- **WHEN** a file whose kind is not recognized is dropped
- **THEN** the launcher reports it and changes nothing

#### Scenario: A BIOS file is recognized by size

- **WHEN** a `.bin` file of 512 KiB is dropped
- **THEN** it is treated as a BIOS rather than a raw disc image

### Requirement: A failed boot is reported in the window

The application SHALL show the reason a boot or media change failed in the
launcher instead of exiting or leaving the window without explanation.

#### Scenario: Unreadable disc

- **WHEN** a selected disc cannot be loaded
- **THEN** the launcher shows the loader's reason and remains usable

#### Scenario: A failed boot does not end the process

- **WHEN** a boot fails
- **THEN** the window keeps running so another medium can be chosen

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

### Requirement: Only the windowed application reads the settings file

The headless command-line emulator SHALL NOT read or write `slopstation.ini`, so
headless runs stay identical to a run with no settings file present.

#### Scenario: CLI ignores the file

- **WHEN** `slopstation.ini` exists and the headless emulator is run
- **THEN** it uses only its command-line options and leaves the file untouched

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

### Requirement: Fast boot is an emulation setting

The windowed application SHALL offer a `Fast boot` toggle under
`Settings > Emulation`. The setting SHALL default to off, SHALL be stored as
`[emulation] fast_boot` in `slopstation.ini`, and SHALL be overridden by an
explicit `--fast-boot` or `--no-fast-boot` command-line option for that run.
Changing it while a game runs SHALL leave the running machine unaffected and
apply on the next boot.

#### Scenario: Launcher shows fast boot off by default

- **WHEN** the windowed application opens with no settings file
- **THEN** `Settings > Emulation` shows `Fast boot` disabled

#### Scenario: Fast boot choice persists

- **WHEN** the user enables `Fast boot` and closes the application
- **THEN** `slopstation.ini` stores `[emulation] fast_boot = 1` and the next run shows the setting enabled

#### Scenario: Fast boot waits for the next boot

- **WHEN** the user toggles `Fast boot` while a game is running
- **THEN** the running game is unaffected, the menu marks the change as applying on the next boot, and the next boot uses the new value

#### Scenario: Command-line fast boot overrides the saved setting

- **WHEN** `slopstation.ini` enables fast boot and the application is given `--no-fast-boot`
- **THEN** that run uses the full BIOS shell boot

### Requirement: The launcher discovers BIOS images beside the executable

On startup, the windowed application SHALL scan the directory containing its
executable for regular files of 512 KiB and list their names in the launcher as
selectable BIOS images. Selecting a listed file SHALL set the BIOS path as if
chosen from the file dialog and persist it like a normal BIOS selection. Files
of other sizes and subdirectories SHALL NOT be listed, and a discovered BIOS
SHALL NOT be selected automatically.

#### Scenario: Local BIOS is listed

- **WHEN** a 512 KiB BIOS file sits beside the executable and the launcher opens
- **THEN** the launcher lists that file as a selectable BIOS image

#### Scenario: Selecting a local BIOS updates the selection

- **WHEN** the user selects a listed local BIOS image
- **THEN** the BIOS row shows its full path, Boot becomes available when a disc or executable is selected, and the choice persists like a file-dialog selection

#### Scenario: Non-BIOS files are ignored

- **WHEN** the executable directory contains files of other sizes or subdirectories
- **THEN** only regular 512 KiB files are listed as local BIOS images

#### Scenario: Removed BIOS stays removed

- **WHEN** the user removes the BIOS selection and restarts while the local BIOS file is still present
- **THEN** the BIOS row stays empty and Boot remains unavailable until the user selects a BIOS again
