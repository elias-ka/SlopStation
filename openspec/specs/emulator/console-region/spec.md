# emulator/console-region Specification

## Purpose

Defines which console region the emulated machine presents to software, how that region is chosen from the host setting, the loaded program, and the mounted disc, and that it describes the console rather than mutable device state.

## Requirements

### Requirement: Console region resolution prefers the loaded program

The machine SHALL use an explicitly configured console region when one is
given. Otherwise it SHALL resolve the region from the sideloaded PS-X EXE
header marker at offset `0x4C`, then from the mounted disc's license area, then
from the BIOS version string's region letter, and finally default to America. A
zero-filled header, a missing license area, or a BIOS without a region letter
SHALL supply no region.

#### Scenario: Europe from the program header

- **WHEN** a PS-EXE whose header marker names Europe is loaded with no disc mounted
- **THEN** the machine region is Europe

#### Scenario: Japan from the program header

- **WHEN** a PS-EXE whose header marker names Japan is loaded
- **THEN** the machine region is Japan

#### Scenario: License area supplies the region

- **WHEN** the loaded program has no header marker and the mounted disc's license area reports Europe
- **THEN** the machine region is Europe

#### Scenario: BIOS supplies the region

- **WHEN** the loaded program has no header marker, no disc is mounted, and the BIOS version string ends with `E`
- **THEN** the machine region is Europe

#### Scenario: No source supplies a region

- **WHEN** the loaded program has a zero-filled header, the image has no license area, and the BIOS has no version string
- **THEN** the machine region is America

#### Scenario: Explicit selection wins

- **WHEN** the host selects Japan and the loaded program's header names Europe
- **THEN** the machine region is Japan

### Requirement: Console region survives a machine reset

The machine SHALL retain its console region across a machine reset, because the
region describes the console rather than device state.

#### Scenario: Reset keeps the region

- **WHEN** a machine created for Europe is reset
- **THEN** the machine region is still Europe

### Requirement: Console region selects the video standard at game start

When a game starts on a machine whose console region is Europe, the video
standard SHALL be PAL before the game's first instruction. On America and Japan
the standard SHALL be NTSC. The game's later display-mode writes SHALL still
select the mode they name.

#### Scenario: PAL game start

- **WHEN** a Europe program begins execution
- **THEN** the GPU is in PAL mode and, from the next field boundary, fields span 314 lines

#### Scenario: NTSC game start

- **WHEN** an America or Japan program begins execution
- **THEN** the GPU is in NTSC mode and completes its first field after 263 lines

#### Scenario: The game overrides the starting standard

- **WHEN** a Europe program writes `GP1(08)` with bit 3 clear before the first field completes
- **THEN** subsequent fields use NTSC timing

### Requirement: PS-X EXE region marker matches exactly at offset 0x4C

When resolving a console region from a PS-X EXE header, the emulator SHALL
compare the exact ASCII marker at offset `0x4C` case-sensitively with the full
North America, Japan, or Europe strings. Marker text elsewhere in the header,
lowercase variants, or a zero-filled marker SHALL supply no region.

#### Scenario: Exact North America marker

- **WHEN** a PS-X EXE header starts at `0x4C` with `Sony Computer Entertainment Inc. for North America area`
- **THEN** the program supplies America as its region

#### Scenario: Exact Japan marker

- **WHEN** a PS-X EXE header starts at `0x4C` with `Sony Computer Entertainment Inc. for Japan area`
- **THEN** the program supplies Japan as its region

#### Scenario: Exact Europe marker

- **WHEN** a PS-X EXE header starts at `0x4C` with `Sony Computer Entertainment Inc. for Europe area`
- **THEN** the program supplies Europe as its region

#### Scenario: Lowercase marker does not match

- **WHEN** a PS-X EXE header at `0x4C` contains a lowercase version of the Europe marker
- **THEN** the program supplies no region and the caller's fallback is used

#### Scenario: Marker text elsewhere does not match

- **WHEN** the exact region marker text appears in the header outside offset `0x4C`, or is not at the start of the marker field
- **THEN** the program supplies no region and the caller's fallback is used
