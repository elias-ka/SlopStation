# Spec Delta

## ADDED Requirements

### Requirement: Fast boot flags are shared options

The headless executable and the windowed application SHALL both accept the
valueless `--fast-boot` and `--no-fast-boot` options. The last flag on the
command line SHALL win, and both help texts SHALL list the two options.

#### Scenario: Headless CLI accepts fast boot

- **WHEN** the headless executable is given `--fast-boot` with a BIOS and a disc
- **THEN** it runs the disc boot with fast boot enabled

#### Scenario: Windowed application accepts fast boot

- **WHEN** the windowed application is given `--fast-boot` with a BIOS and a disc
- **THEN** it runs the disc boot with fast boot enabled

#### Scenario: Last flag wins

- **WHEN** either frontend is given `--fast-boot` followed by `--no-fast-boot`
- **THEN** fast boot is disabled for that run

#### Scenario: Help lists fast boot options

- **WHEN** either executable is given `--help`
- **THEN** the usage text lists `--fast-boot` and `--no-fast-boot`

### Requirement: Fast boot defaults without flags

Without either fast boot flag, the headless executable SHALL run with fast
boot off, and the windowed application SHALL follow the stored
`[emulation] fast_boot` setting. The headless executable SHALL NOT read the
settings file for this.

#### Scenario: Headless CLI defaults to full boot

- **WHEN** the headless executable is given a BIOS and a disc without a fast boot flag
- **THEN** the BIOS runs the full shell boot

#### Scenario: Headless CLI ignores the settings file

- **WHEN** `slopstation.ini` enables fast boot and the headless executable runs without a fast boot flag
- **THEN** the headless run uses full boot and leaves the settings file untouched
