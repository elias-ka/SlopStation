# platform/host-cli Specification

## Purpose

Defines how the command-line entry points (the emulator, the benchmark, and
the test runners) parse options, so malformed input fails with a diagnostic
instead of being silently coerced into a value.

## Requirements

### Requirement: Numeric option values are complete and in range

A numeric option SHALL accept only a complete base-10 token of the option's
value type and documented range. It SHALL reject a token with trailing
characters, a leading sign on an unsigned option, surrounding whitespace, an
empty value, or an out-of-range value. On rejection the process SHALL print a
diagnostic and exit with a non-zero status without starting the workload.

#### Scenario: Trailing characters are rejected
- **WHEN** the emulator or a test runner is given `--budget 1000x`
- **THEN** it reports an invalid value and exits non-zero without running a test

#### Scenario: A negative unsigned value is rejected
- **WHEN** a runner is given `--budget -1`
- **THEN** it reports an invalid value and exits non-zero instead of wrapping the value

#### Scenario: An out-of-range value is rejected
- **WHEN** the windowed application is given `--scale 9`
- **THEN** it reports an invalid scale and exits non-zero

#### Scenario: A valid value is accepted
- **WHEN** the windowed application is given `--scale 2`
- **THEN** it starts with window scale 2

### Requirement: Missing values, unknown options, and help are diagnosed

An option that requires a value SHALL fail when no following argument exists.
An unknown option SHALL fail with a diagnostic. `--help` or `-h` SHALL print
usage and exit successfully without starting the workload.

#### Scenario: A missing value is rejected
- **WHEN** a runner is given `--manifest` as the final argument
- **THEN** it reports the missing value and exits non-zero

#### Scenario: An unknown option is rejected
- **WHEN** a runner is given `--bogus`
- **THEN** it prints the unknown option and exits non-zero

#### Scenario: Help exits successfully
- **WHEN** the command-line executable or the windowed application is given `--help`
- **THEN** it prints usage and exits zero without emulating or loading a ROM

### Requirement: The CLI and the windowed application are peer frontends

The build SHALL provide a headless command-line executable and a windowed
application executable over one shared option table. The CLI SHALL accept the
options for a headless run, and the application SHALL accept the options for a
windowed run. Neither program SHALL start the other.

#### Scenario: The CLI runs headless
- **WHEN** the command-line executable is given a disc path
- **THEN** it emulates headless with no window and no application process

#### Scenario: The application runs directly
- **WHEN** the windowed application is given a disc path
- **THEN** it opens the window and emulates with no command-line process

#### Scenario: Shared options behave the same
- **WHEN** an option common to both frontends is given to either one
- **THEN** both parse it identically and reject the same invalid values

### Requirement: Window-only options belong to the application

The window scale, texture filter, no-audio, and audio-stats options SHALL be
accepted by the windowed application and SHALL NOT appear in the CLI help. The
CLI SHALL reject them as unknown options with a diagnostic and a non-zero exit
status.

#### Scenario: The application accepts window options
- **WHEN** the windowed application is given `--scale 2`
- **THEN** it opens the window at scale 2

#### Scenario: The CLI help omits window options
- **WHEN** the command-line executable is given `--help`
- **THEN** the help text lists no scale, filter, no-audio, or audio-stats option

#### Scenario: The CLI rejects a window option
- **WHEN** the command-line executable is given `--scale 2`
- **THEN** it reports an unknown option and exits non-zero without emulating

### Requirement: The windowed application starts without media

The windowed application SHALL accept a command line that names no BIOS, disc,
or executable and SHALL open its launcher instead of reporting missing paths and
exiting. The headless command-line emulator SHALL keep requiring a runnable
source.

#### Scenario: The application opens the launcher

- **WHEN** the windowed application is started with no arguments
- **THEN** it opens the launcher window and exits zero when that window is closed

#### Scenario: The CLI still requires a source

- **WHEN** the headless emulator is given no BIOS, disc, or executable path
- **THEN** it reports the missing source and exits non-zero

#### Scenario: Help is unchanged

- **WHEN** either executable is given `--help`
- **THEN** it prints usage and exits zero without opening a window or emulating

### Requirement: The binaries report their version

`slopstation` and `slopstation_cli` SHALL accept `--version`, print the version they were built
from on one line, and exit zero without opening a window, loading media, or
reading the settings file. A build with no release version assigned SHALL print
a value that identifies it as a development build.

#### Scenario: The windowed application reports its version

- **WHEN** `slopstation --version` runs
- **THEN** it prints one version line and exits zero without opening a window

#### Scenario: The headless emulator reports its version

- **WHEN** `slopstation_cli --version` runs
- **THEN** it prints the same version as `slopstation --version` and exits zero without loading a BIOS or disc

#### Scenario: A packaged build reports its tag

- **WHEN** a release build made from tag `v0.1.0` is asked for its version
- **THEN** it prints `0.1.0`

#### Scenario: A local build identifies as development

- **WHEN** a build configured without an explicit release version is asked for its version
- **THEN** the printed value marks it as a development build rather than claiming a release version

#### Scenario: Help names the version option

- **WHEN** either executable is given `--help`
- **THEN** the usage text lists `--version` among its options

#### Scenario: Version does not disturb the settings file

- **WHEN** `slopstation --version` runs in a directory containing `slopstation.ini`
- **THEN** the file is left unchanged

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
