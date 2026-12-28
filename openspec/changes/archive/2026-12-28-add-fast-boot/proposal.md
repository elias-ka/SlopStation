# Proposal

## Why

Disc boots currently run the full BIOS shell, which shows the SCE logo animation
and the license screen before loading the game. An opt-in fast-boot mode should
skip those screens while still booting from the real BIOS and loading the disc
through the emulated CD-ROM, so users who want to get straight into the game
can do so without changing the default boot behavior.

## What Changes

- Add an opt-in `fast_boot` emulation setting, **default off**.
  - Exposed as `Settings > Emulation` in the windowed application.
  - Persisted as `[emulation] fast_boot` in `slopstation.ini`; **applies on the
    next boot** like the other boot-time emulation settings.
  - Exposed to both frontends as `--fast-boot` and `--no-fast-boot`.
- When fast boot is enabled for a BIOS + disc boot with no host PS-EXE, patch
  the **in-memory** BIOS copy (never the file on disk) so the shell launch
  routine returns to the kernel bootstrap after enabling the display. The
  kernel bootstrap then reads `SYSTEM.CNF` and loads the boot executable
  through the emulated CD-ROM.
  - The SCE logo animation, license screen, and shell GUI do not execute.
  - The shell's license/region check is skipped; console region selection
    (`--region`, then disc, then BIOS) is unchanged.
  - Identify the 512 KiB PS1 BIOS by MD5 against a built-in table of known
    PS1 BIOS models, versions, hashes, regions, and Type 1 fast-boot entries.
  - Patch the shell-copy routine when its pattern is present; otherwise use
    the shell-entry fallback at ROM offset `0x18000` for a known Type 1 BIOS.
  - If the BIOS hash is unknown, log the reason and fall back to the full
    boot; never patch an unrecognized BIOS.
- Fast boot applies only to disc boots without a host PS-EXE. BIOS-only boots
  and host PS-EXE sideloads are unchanged. With fast boot off, the existing
  full BIOS shell boot is unchanged.
- Update the affected behavior specs for disc boot, the application shell, and
  the shared command-line options.

### Out of scope

- Host-side disc filesystem parsing, host loading of disc executables, or an
  HLE BIOS.
- Forcing fast boot automatically on region mismatches; fast boot only skips
  the shell check when the user enables it.
- Presentation fast-forwarding, frame skipping, or removing the existing
  requirement to present completed fields while booting.
- Boot menu behavior, non-PS1/audio discs, and non-512 KiB PS2 BIOS images.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `emulator/disc-boot`: adds the fast-boot disc path that patches the in-memory
  BIOS to bypass the shell, defines guest CD-ROM reads and boot-frame behavior
  under fast boot, and keeps the existing full-boot requirements as the default.
- `platform/app-shell`: adds the fast-boot setting in `Settings > Emulation`,
  its persistence, and its next-boot behavior.
- `platform/host-cli`: adds the shared `--fast-boot` / `--no-fast-boot` options
  accepted by both the headless CLI and the windowed application.

## Impact

Affected subsystems and source areas:

- `src/platform/launch.*` — load the BIOS copy, identify/patch it for fast boot,
  and pass the fast-boot choice into machine creation.
- `src/emulator/` — a small in-memory BIOS patch helper and any machine config
  needed so the patched image is copied into `bios_ram`; no disk writes.
- `src/platform/options.*`, `src/platform/settings.*` — option parsing, help,
  and `slopstation.ini` load/save.
- `src/app/ui.*`, `src/app/main.cpp` — Settings > Emulation toggle and saving.
- Tests/verification through existing disc boots, CLI runs, ctest, and the
  PeterLemon/GPU manifests; no new hardware unit tests.

Hardware reference for the affected behavior:

- `ps1_docs/kernelbios/overview.md` — the BIOS boot normally displays the Sony
  intro before booting a disc.
- `ps1_docs/kernelbios/memory-map.md` — kernel part 1/part 2 and the
  intro/bootmenu region at `BFC18000h`.
- `ps1_docs/kernelbios/patches.md` — the `80030000h` shell/GUI entry and BIOS
  patch conventions.
- `ps1_docs/kernelbios/cdrom-functions.md` — `_96_init` and the BIOS CD-ROM
  device setup used by the boot path.
- `ps1_docs/gpu/display-control-commands-gp1.md` — GP1(03h) display enable used
  by the in-memory patch.
