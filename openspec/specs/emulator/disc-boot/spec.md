# emulator/disc-boot Specification

## Purpose

Defines how a mounted disc image starts a game on `SlopStation`: the real BIOS runs
through its normal boot sequence and loads the disc's boot executable through
the emulated CD-ROM.

## Requirements

### Requirement: A mounted disc boots through the BIOS shell

When a BIOS image and a disc image are supplied without a host PS-EXE and
fast boot is disabled (the default), the emulator SHALL run the BIOS from reset
through its normal shell boot. The BIOS SHALL initialize the CD-ROM subsystem,
read the disc's `SYSTEM.CNF`, load the boot executable from the mounted image,
and transfer control to it. The host SHALL NOT stop the BIOS at the shell entry
or copy the disc's boot executable into RAM for this path.

#### Scenario: Disc game starts from the BIOS

- **WHEN** the emulator is given a BIOS and a disc image whose boot executable exists and fast boot is off
- **THEN** the BIOS runs its boot sequence, initializes the CD-ROM, loads the executable through the emulated drive, and the game begins executing

#### Scenario: Host does not preload the disc executable

- **WHEN** a disc image is mounted without a host `--exe`
- **THEN** no host-side copy of the disc's boot executable is written to RAM before the BIOS loads it

#### Scenario: Fast boot defaults off

- **WHEN** no command-line option or stored setting enables fast boot
- **THEN** the BIOS runs through its normal shell boot, including the SCE logo and license screen

### Requirement: A host PS-EXE overrides the disc boot

When a BIOS, a disc image, and a host PS-EXE are supplied, the emulator SHALL
boot the BIOS to the PS-EXE sideload hook and load the host executable there.
The disc's boot executable SHALL NOT be started by the BIOS.

#### Scenario: Host executable wins

- **WHEN** the emulator is given a BIOS, a disc image, and a host `--exe`
- **THEN** the host executable is loaded at the sideload hook and the disc's boot executable is not used

### Requirement: Disc boot requires a BIOS image

A mounted disc SHALL be booted only with a BIOS image. When a disc is supplied
without a BIOS, the emulator SHALL report that a BIOS is required and SHALL NOT
host-load the disc's boot executable.

#### Scenario: Disc without a BIOS

- **WHEN** the emulator is given a disc image and no BIOS image
- **THEN** it reports that disc boot requires a BIOS and does not start the disc executable

### Requirement: The BIOS boot frames remain visible

The frontend SHALL present completed fields from reset while the BIOS boots,
initializes the CD-ROM, and loads the disc executable, so the window does not
freeze or stay blank until the game starts. In fast boot, the completed fields
of the kernel/bootstrap boot are presented; the skipped shell's logo and
license frames are not presented.

#### Scenario: Windowed disc boot

- **WHEN** the windowed emulator boots a disc through the BIOS
- **THEN** fields completed during the BIOS boot are presented as they occur and presentation continues when the game starts

#### Scenario: Fast boot still presents boot fields

- **WHEN** the windowed emulator fast-boots a disc
- **THEN** completed kernel/bootstrap fields are presented while the boot proceeds and presentation continues when the game starts

### Requirement: The guest reads the disc through the CD-ROM device

The BIOS's `SYSTEM.CNF` and boot-executable reads SHALL be served by the
emulated CD-ROM from the mounted image in both full boot and fast boot. The
host SHALL NOT resolve or read the disc filesystem on behalf of the guest
during a BIOS disc boot.

#### Scenario: Shell file read

- **WHEN** the BIOS shell opens and reads `SYSTEM.CNF`
- **THEN** the data comes from the emulated CD-ROM drive reading the mounted image

#### Scenario: Fast boot file read

- **WHEN** fast boot runs the kernel bootstrap and it opens and reads
  `SYSTEM.CNF`
- **THEN** the data comes from the emulated CD-ROM drive reading the mounted image

### Requirement: Fast boot skips the shell through an in-memory BIOS patch

When fast boot is enabled for a BIOS and disc boot with no host PS-EXE, the
emulator SHALL patch only the in-memory BIOS copy, never the BIOS file on disk,
so the shell launch returns to the kernel bootstrap after enabling the display.
The SCE logo, license screen, and shell GUI SHALL NOT execute; the kernel
bootstrap SHALL load the disc executable through the emulated CD-ROM.

#### Scenario: Fast boot starts without shell screens

- **WHEN** the emulator is given a supported BIOS and a disc image with fast boot enabled
- **THEN** the SCE logo, license screen, and shell GUI are not presented, the kernel bootstrap loads the executable through the emulated drive, and the game begins executing

#### Scenario: BIOS image on disk is untouched

- **WHEN** a fast boot disc session runs
- **THEN** the BIOS file on disk is byte-for-byte unchanged

### Requirement: Fast boot bypasses the shell license and region check

When fast boot is enabled, the shell's license and region check SHALL be
skipped so a disc whose region differs from the BIOS region is not refused by
the shell. Console region selection from the explicit region option, disc
license, and BIOS version SHALL remain unchanged.

#### Scenario: Mismatched region disc boots

- **WHEN** fast boot is enabled with a region-checking BIOS and a disc from a different region
- **THEN** the disc boot proceeds using the selected console region without a shell refusal

#### Scenario: Full boot keeps the shell check

- **WHEN** fast boot is disabled
- **THEN** the BIOS shell runs and preserves its own license and region behavior

### Requirement: Fast boot identifies known PS1 BIOS images

When fast boot is enabled for a 512 KiB PS1 BIOS, the emulator SHALL identify
the image by MD5 against a built-in table of known PS1 BIOS entries before
patching. A known Type 1 BIOS SHALL be patched with the display-enable and
return stub: at the shell-copy routine when its pattern is present, otherwise
at the shell entry at ROM offset `0x18000`. Unknown BIOS images SHALL NOT be
patched and SHALL fall back to full boot, reporting the fallback.

#### Scenario: Known BIOS patches the shell-copy routine

- **WHEN** a known Type 1 BIOS with the shell-copy routine pattern boots a disc with fast boot enabled
- **THEN** the stub is applied at the routine offset and the shell is skipped

#### Scenario: Known BIOS uses the shell-entry fallback

- **WHEN** a known Type 1 BIOS without the shell-copy routine pattern boots a disc with fast boot enabled
- **THEN** the stub is applied at ROM offset `0x18000` and the shell is skipped

#### Scenario: Unknown BIOS runs full boot

- **WHEN** fast boot is enabled with a BIOS image whose MD5 is not in the known PS1 table
- **THEN** the emulator does not patch the image, logs the fallback, and runs the full shell boot normally

### Requirement: Fast boot leaves other boot paths unchanged

Fast boot SHALL affect only BIOS and disc boots without a host PS-EXE. A host
PS-EXE SHALL still sideload at the existing hook, and a BIOS-only boot SHALL
still take the full boot path.

#### Scenario: Host executable is unaffected

- **WHEN** a BIOS, a disc, and a host `--exe` are supplied with fast boot enabled
- **THEN** the host executable sideloads at the hook and the disc's boot executable is not used

#### Scenario: BIOS-only boot is unaffected

- **WHEN** only a BIOS is supplied with fast boot enabled
- **THEN** the BIOS takes its normal full boot path
