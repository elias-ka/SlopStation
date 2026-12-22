# Spec Delta

## ADDED Requirements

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
