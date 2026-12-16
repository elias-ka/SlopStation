# platform/release-package Specification

## Purpose

Defines what a slopstation release archive is: the files a user receives, what they can
run after unpacking it without installing anything, and the notices that must
travel with the binaries.

## Requirements

### Requirement: A release archive runs after unpacking

Unpacking a release archive SHALL produce a directory from which the windowed
application and the headless emulator both start, with no installer, no
emulator-specific environment variable, and no separately installed C++
runtime. The archive SHALL contain the windowed application, the headless
emulator, and the bundled `fonts/` directory the shell looks for.

#### Scenario: The Windows archive starts on a clean machine

- **WHEN** the Windows archive is unpacked on a 64-bit Windows machine that has no Visual C++ redistributable installed
- **THEN** `slopstation.exe` starts and opens the launcher window

#### Scenario: The Linux archive starts after unpacking

- **WHEN** the Linux archive is unpacked on a 64-bit Linux desktop
- **THEN** `./slopstation` opens the launcher window

#### Scenario: The Linux archive runs under Wayland

- **WHEN** the unpacked `slopstation` is started in a Wayland session with `SDL_VIDEO_DRIVER=wayland`
- **THEN** the window opens through the Wayland backend instead of requiring an X11 server

#### Scenario: The headless emulator starts from the same directory

- **WHEN** the unpacked `slopstation_cli` is given `--help`
- **THEN** it prints usage and exits zero without needing a display

#### Scenario: The bundled fonts are present

- **WHEN** the archive is unpacked
- **THEN** `fonts/Inter-Regular.ttf` and `fonts/Inter-SemiBold.ttf` exist beside the windowed application

#### Scenario: The user's settings file is not shipped

- **WHEN** the archive is unpacked
- **THEN** it contains no `slopstation.ini`, log, or memory-card file from the build machine

### Requirement: The archive documents the BIOS requirement

The archive SHALL include a README that states a PlayStation BIOS image is not
distributed with slopstation, names the expected image size, and explains how to supply
it before booting a disc.

#### Scenario: A new user reads how to start

- **WHEN** a user opens the README from an unpacked archive
- **THEN** it explains that a BIOS image must be supplied and how the launcher and command line accept it

#### Scenario: The archive contains no BIOS image

- **WHEN** the archive contents are listed
- **THEN** no file is a 512 KiB BIOS image

### Requirement: The archive carries third-party license notices

The archive SHALL include the license texts for the third-party code and fonts
it redistributes: SDL3, Dear ImGui, spdlog, asmjit, stb, and the Inter font.

#### Scenario: Notices travel with the binaries

- **WHEN** the archive is unpacked
- **THEN** a license notice directory is present and names every redistributed third-party component

### Requirement: The archive carries the project license

The archive SHALL include the project's `UNLICENSE` beside the README, separate
from the third-party notices.

#### Scenario: The project license ships

- **WHEN** the archive is unpacked
- **THEN** `UNLICENSE` is present and states that the project is released into the public domain

### Requirement: Release archives are named for their version and platform

A release archive SHALL be named `slopstation-<version>-<platform>-<arch>` with the
platform's usual compression suffix, and the binaries it contains SHALL report
the same version.

#### Scenario: Tag name becomes the archive version

- **WHEN** the release workflow runs for tag `v0.1.0`
- **THEN** the Windows artifact is `slopstation-0.1.0-windows-x64.zip` and the Linux artifact is `slopstation-0.1.0-linux-x64.tar.gz`

#### Scenario: The packaged binary reports the archive version

- **WHEN** `slopstation --version` runs from an unpacked `slopstation-0.1.0` archive
- **THEN** it prints `0.1.0`

### Requirement: The archive contains only release files

The archive SHALL contain the windowed application, the headless emulator, the
bundled fonts, the README, and the license notices, and SHALL NOT contain test
runners, the benchmark, the debug client, build intermediates, or stale
artifacts from earlier build configurations.

#### Scenario: Developer tools are absent

- **WHEN** the archive contents are listed
- **THEN** no test runner, `slopstation_bench`, or `slopstation_dbg` binary is present

#### Scenario: Stale build outputs are absent

- **WHEN** the archive contents are listed
- **THEN** it contains no object files, PDBs, or executables that are not part of the release

### Requirement: Windows emulator executables carry the application icon

The Windows builds of `slopstation` and `slopstation_cli` SHALL embed the
SlopStation icon as their first icon resource group, containing standard
Explorer and taskbar sizes from 16 through 256 pixels. The icon SHALL travel
inside the executable, with no separate icon file required in the release
archive.

#### Scenario: Windows executables contain the icon group

- **WHEN** a Windows build produces `slopstation.exe` and `slopstation_cli.exe`
- **THEN** both executables contain the embedded SlopStation icon group and their associated icon extracts as the blue `S` mark rather than the generic Windows application icon

#### Scenario: The windowed application's window uses the executable icon

- **WHEN** the windowed application opens its window on Windows
- **THEN** the window class uses the executable's embedded icon as its default icon

#### Scenario: No separate archive icon file is needed

- **WHEN** a Windows release archive is unpacked
- **THEN** the executables already carry the icon and no extra icon file is required
