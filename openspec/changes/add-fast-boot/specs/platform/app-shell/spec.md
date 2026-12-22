# Spec Delta

## ADDED Requirements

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
