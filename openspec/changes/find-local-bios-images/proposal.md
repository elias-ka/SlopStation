# Proposal

## Why

The launcher requires the user to open a file dialog to pick a BIOS image even
when a suitable 512 KiB BIOS file sits beside the executable. The application
should discover those local BIOS images and make them selectable directly from
the launcher.

## What Changes

- Add a cross-platform directory listing helper to the core OS layer.
- Add a host BIOS scan over the executable directory that finds regular files of
  exactly the supported 512 KiB BIOS size and returns their names and full
  paths, sorted by name.
- Show the discovered BIOS images in the launcher as selectable entries.
  Selecting one sets the BIOS path exactly like choosing it from the file
  dialog, and the choice persists through the existing settings path.
- Do not auto-select a discovered BIOS: an explicitly removed or unset BIOS row
  stays empty until the user chooses one, preserving existing removal behavior.
- Scan only in the windowed application; the headless CLI keeps explicit BIOS
  paths. Files of other sizes and subdirectories are ignored.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `platform/app-shell`: adds launcher discovery and selection of supported BIOS
  images found beside the executable.

## Impact

- `src/core/base.h`, `src/core/win32_base.cpp`, `src/core/posix_base.cpp`:
  directory listing.
- New `src/platform/bios_scan.h` / `bios_scan.cpp`: executable-directory BIOS
  discovery.
- `src/app/ui.h`, `src/app/ui.cpp`, `src/app/main.cpp`: launcher list and
  selection wiring.
- `src/tests/test_base.cpp`, `docs/launcher.md`.
- No emulator machine, CD-ROM, GPU, or headless CLI behavior changes.
