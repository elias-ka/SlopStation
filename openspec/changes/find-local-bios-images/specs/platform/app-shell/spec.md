# Spec Delta

## ADDED Requirements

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
