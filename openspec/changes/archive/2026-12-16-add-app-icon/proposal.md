# Proposal

## Why

The Windows emulator executables currently carry no icon resource, so Explorer
and the windowed application's taskbar entry show the generic default
application icon. The windowed application already has a dark grey and blue
visual identity; its executable should carry a matching icon.

## What Changes

- Add a multi-size SlopStation application icon asset (16 through 256 pixels,
  transparent rounded-square background with a blue `S`).
- Embed the icon as the first icon group resource in the Windows
  `slopstation.exe` and `slopstation_cli.exe` builds, using a shared resource
  script and CMake's Windows resource compiler support.
- No separate icon file is added to release archives: the icon travels inside
  the executables, and SDL uses the executable's icon resource as the default
  window icon on Windows.

Out of scope: auxiliary executables (`slopstation_dbg`, test runners, the
benchmark), Linux desktop-entry installation or window icon overrides, and
changes to the window icon on non-Windows platforms.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `platform/release-package`: the Windows emulator executables carry an
  embedded application icon available to Explorer, the taskbar, and the
  windowed application without an extra file in the archive.

## Impact

- `src/app/slopstation.ico`: new multi-size icon asset.
- `src/app/slopstation.rc`: Windows icon resource shared by the emulator
  executables.
- `src/CMakeLists.txt`: enable the `RC` language on Windows and attach the
  resource to `slopstation` and `slopstation_cli`.
