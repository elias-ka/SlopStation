## ADDED Requirements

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
