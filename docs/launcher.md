# The launcher and `slopstation.ini`

`slopstation` is the windowed application. Started without arguments it always opens
the launcher: BIOS, disc, and executable rows, a recent-media list, and Boot.
Paths remembered in `slopstation.ini` pre-fill those rows but never boot on their own.
Started with `--cd` or `--exe` it boots straight away and the menu bar drives
the running game. `slopstation_cli` is the headless emulator; it never reads or writes
the settings file.

BIOS images placed in the same directory as `slopstation.exe` are found at
startup and listed in the launcher under `BIOS beside executable`. Only regular
files of 512 KiB are listed; selecting one fills the BIOS row and is remembered
like a file-dialog selection. A removed or empty BIOS row stays empty on the
next run until one is selected.

Disc and executable are alternative boot sources in the launcher: selecting
one clears the other, because a host PS-EXE sideloads at the BIOS hook and
overrides the disc boot, so only one of them can be what Boot starts. Each
populated row also has a red X button that detaches the medium back to
`(none)`; removals are remembered like selections. Giving both `--cd` and
`--exe` on the command line still boots the executable with the disc mounted
for its CD reads, and either can then be removed after returning to the
launcher.

## Settings file

The application stores its settings in `slopstation.ini` next to `slopstation.exe` (or the
binary on Linux). The file is written atomically through `slopstation.ini.tmp` whenever
a setting changes, and is created on the first change.

Precedence is: built-in defaults, then `slopstation.ini`, then explicit command-line
options. A one-off flag is not written back; only values changed in the menus,
and media chosen in the launcher or by drag and drop, are stored.

A missing file is fine. A key with an unparseable value keeps its default and
appears as a warning in the launcher. Unknown sections and keys are ignored.

Relative paths are resolved against the working directory, exactly like the
command line. The file dialogs store absolute paths.

### Format

```ini
[paths]
bios = roms/SCPH1001.BIN
disc =
exe  =

[recent]
0 = roms/tests/bin/cpu/cop.exe

[video]
window_x     = 0
window_y     = 0
window_width = 960
window_height = 720
fullscreen   = 0
vsync        = 1

[audio]
enabled = 1
volume  = 100

[emulation]
region    = auto
jit       = auto
fastmem   = auto
fast_boot = 0
cache     = 1

[cards]
card0 =
card1 =

[controllers]
port1 =
port2 =
rumble = 1
```

| Section | Key | Values |
| --- | --- | --- |
| `[paths]` | `bios`, `disc`, `exe` | file paths, empty for none |
| `[recent]` | `0` .. `7` | newest first |
| `[video]` | `window_x`, `window_y` | saved windowed position (only after a user move or resize) |
| | `window_width`, `window_height` | saved windowed size; when present, `--scale` overrides it for that run only |
| | `fullscreen` | `0` or `1` |
| | `vsync` | `0` or `1` |

A legacy `[video] scale` key is still read to size the first window when no
window geometry is saved; it is not written back. One-shot window size choices
(`--scale`, the Window Size menu, `Ctrl +`/`Ctrl -`) are not stored.
| `[audio]` | `enabled` | `0` or `1` |
| | `volume` | `0` .. `100` percent |
| `[emulation]` | `region` | `auto`, `america`, `europe`, `japan` |
| | `jit` | `off`, `on`, `auto` |
| | `fastmem` | `off`, `on`, `auto` |
| | `fast_boot` | `0` or `1`, skip the BIOS shell/logo/license screens on disc boot (default `0`) |
| | `cache` | `0` or `1`, block cache |
| `[cards]` | `card0`, `card1` | 128 KiB memory-card images |
| `[controllers]` | `port1`, `port2` | saved controller identity (32 hex GUID digits plus optional `:` and hex serial), empty for automatic |
| | `rumble` | `0` or `1`, host rumble motor enable |

`0`/`1`, `true`/`false`, and `on`/`off` are accepted for every boolean.
`fast_boot` defaults to off and only affects disc boots without a host
executable; when enabled on a supported BIOS it skips the shell, logo, and
license screens while the guest still reads the disc through the emulated
CD-ROM. Unsupported BIOS images fall back to the full boot.

## Controllers

Up to two connected SDL gamepads drive the two PlayStation controller ports
independently, while the keyboard remains combined into port 1. The
`Controllers` category of the Settings dialog shows both ports with their
assigned controller or `None`, lists connected controllers (including
unassigned ones), applies a different assignment or swap immediately, and
persists the chosen identities in `slopstation.ini`. Without a saved choice,
connected gamepads fill free ports in connection order. Disconnecting a gamepad
releases its port.

Button mapping follows physical position regardless of printer glyphs: the
bottom/right/left/top face buttons are Cross/Circle/Square/Triangle, Back is
Select, Start is Start, shoulders are L1/R1, triggers past half travel are
L2/R2, the directional pad is the PS1 directional buttons, and stick clicks
are L3/R3. The sticks feed the DualShock right/left analog axes with a center
deadzone. While the emulated pad is in digital mode, the left stick also
presses the directional buttons; while in analog mode, directions stay on the
d-pad.

Each port's `Analog` control is the equivalent of pressing an original
controller's Analog button: a game can also switch modes itself, and a mode
locked by the game ignores the control until it unlocks. A boot or reset starts
the pad in digital mode again. `Rumble` controls host vibration; both settings
apply while a game runs, with the Rumble choice stored in `slopstation.ini`.

Extra controller mappings from [SDL_GameControllerDB](https://github.com/mdqinc/SDL_GameControllerDB)
can be supplied as `gamecontrollerdb.txt` next to the executable. SDL's
built-in mappings remain the fallback when the file is absent. A file that
exists but cannot be loaded produces a warning and the application continues
with the built-in mappings.

## Settings dialog

`SlopStation > Settings...` opens a modal Settings dialog in both the launcher
and while a game runs. Its categories are listed on the left — `Video`,
`Audio`, `Emulation`, `Memory Cards`, and `Controllers` — and the selected
category's settings appear as labeled rows on the right. Changes are saved
automatically; `Close` dismisses the dialog without changing the current
machine state. Boot-time pages show a next-boot note while a game runs.

## Status bar

A bottom status bar is shown in the launcher and while a game runs or is
paused. It displays the live frame rate, frame time in ms/frame, and audio queue
depth in ms. On the right, the Mute/Unmute button toggles audio output and the
volume slider adjusts output volume; both take effect immediately and persist
in `slopstation.ini`. The window title does not include frame stats.

## Window shortcuts

`F11` toggles fullscreen in every state and persists the choice like the
Fullscreen setting. `Ctrl +` and `Ctrl -` step the window size by one whole
multiple of the current base image, clamped between 1x and the largest multiple
that fits the display; the resize is a one-shot request and is not stored as a
setting. Keypad plus and minus work as well.

## What applies when

Video and audio changes take effect immediately: fullscreen, presentation sync,
and volume; a Window Size choice resizes once without being stored. Controller
assignment, the Analog control, and the
Rumble toggle also apply immediately; the controller identities and Rumble
choice persist, while a pad's current analog mode resets at the next boot.
Emulation settings and the memory-card slots are marked **restart required**
while a game runs; they are saved at once and applied at the next boot.

## Drag and drop

Dropping a file on the window routes it by kind:

| Dropped file | Treated as |
| --- | --- |
| `.cue`, `.iso` | disc image |
| `.bin` of exactly 512 KiB | BIOS |
| any other `.bin` | raw disc image |
| `.exe` | PS-EXE |

In the launcher the file fills the matching row; the game still waits for
Boot. While a game runs, a disc or executable replaces the running game,
starting from power-on with the new media's title. Any other file is reported
in the launcher and changes nothing.

## Menu commands

The `SlopStation` menu in the launcher offers Boot, Settings..., and Quit.
While a game runs it offers Pause (or Resume), Reset, Open Disc, Return to
Launcher, Settings..., and Quit; `Help > About SlopStation` shows the controls. Reset restarts the same media
from power-on; Return to Launcher writes the memory cards and shows the
launcher again.

