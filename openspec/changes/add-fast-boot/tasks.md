# Tasks

## 1. Option, settings, and UI plumbing

- [x] 1.1 Add `bool fast_boot = false` to `Options` and parse `--fast-boot` /
  `--no-fast-boot` for both frontends in `options_parse` (last flag wins), and
  list both options in both help texts. Verify with
  `cmake --build --preset x64-windows-rel` and `slopstation_cli --help` /
  `slopstation --help`; add host-layer parser checks alongside the existing
  option tests in `src/tests/test_base.cpp`.
- [x] 1.2 Load and save `[emulation] fast_boot` in `slopstation.ini` as a
  boolean defaulting to off, using the existing bad-value warning path; add
  the `Fast boot` toggle under `Settings > Emulation` with the `locked`
  next-boot behavior and sync it in `app_sync_saved_options`. Verify with
  settings round-trip and damaged-value checks in `src/tests/test_base.cpp`
  and `ctest --test-dir out/build/x64-windows -R slopstation_base --output-on-failure`.
- [x] 1.3 Update `docs/launcher.md` to list `fast_boot` in the `[emulation]`
  settings example and describe that it skips the BIOS shell/logo/license
  path on disc boots and defaults to off. Verify the documented keys match
  `settings_load`/`settings_save`.

## 2. In-memory BIOS fast-boot patch

- [x] 2.1 Add a small emulator-side helper for BIOS fast-boot scanning and
  patching: locate the shell-launch routine byte pattern, and when found
  replace its prologue with `lui at,0x1F80; lui t2,0x0300;
  sw t2,0x1814(at); jr ra; nop` (GP1(03h)=0 display enable and return to the
  bootstrap). Cite `ps1_docs/kernelbios/memory-map.md`,
  `ps1_docs/kernelbios/patches.md`, and
  `ps1_docs/gpu/display-control-commands-gp1.md`. Verify the build succeeds
  and the helper reports the pattern at ROM offset `0x6FF0` for the local
  `roms/SCPH1001.BIN` and `roms/SCPH-102B.BIN`.
- [x] 2.2 Wire fast boot into `launch_prepare`: apply only when `fast_boot` is
  on, a disc is mounted, no host `--exe` is given, and a BIOS is loaded; scan
  the original BIOS; only on a pattern match allocate a 512 KiB copy in the
  launch persistent arena, patch it, and point `MachineConfig.bios` at the
  copy. On no match keep the original BIOS, log the fallback, and run full
  boot. Verify with headless CLI runs using `--fast-boot` on `SCPH1001.BIN`
  and `SCPH-102B.BIN` that the log reports the patched offset and full boot
  is used when the flag is absent; confirm the BIOS file hash is unchanged.

## 3. Fast-boot boot verification

- [x] 3.1 Verify fast boot skips the shell on both reference region paths:
  run a headless disc boot with `--fast-boot` on `SCPH1001.BIN` (NTSC disc,
  e.g. SotN) and `SCPH-102B.BIN` (PAL disc, e.g. Rayman) with `--trace-cd`.
  Confirm no SCE logo/license shell output appears, `SYSTEM.CNF` and the boot
  executable are read through the emulated CD-ROM, and the game reaches its
  first interactive screen.
- [x] 3.2 Verify fast-boot policy edges: a mismatched-region disc boots with
  `--fast-boot` and still uses the selected console region; with fast boot off
  the full shell path and its behavior are unchanged; a temp BIOS copy without
  the shell-launch pattern logs the fallback and runs full boot; a BIOS-only
  boot and a host `--exe` sideload are unchanged with `--fast-boot` set.
- [x] 3.3 Verify the windowed application behavior: `Settings > Emulation`
  shows `Fast boot` off by default, toggling it while running is locked and
  marked as applying on the next boot, the value persists in
  `slopstation.ini`, and `--no-fast-boot` overrides a saved enabled setting.
  Confirm a disc boot with fast boot on skips the logo/license frames while
  still presenting completed boot fields, and Reset repeats the fast-boot
  boot.
- [x] 3.4 Run the full regression set after all code changes:
  `cmake --build --preset x64-windows-rel`;
  `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`;
  `./out/build/x64-windows/bin/slopstation_test_peterlemon --manifest roms/tests/peterlemon_cpu_tests.txt`;
  and the GPU manifest suite if present. Check which ROM suites were
  registered and report any skipped due to missing BIOS/submodules.

## 4. Known PS1 BIOS identification and Type 1A fallback

- [x] 4.1 Add a foundation MD5 helper (`src/core/md5.h` / `md5.cpp`) with
  standard hash vectors in `src/tests/test_base.cpp`; verify with
  `cmake --build --preset x64-windows-rel` and
  `ctest --test-dir out/build/x64-windows -R slopstation_base --output-on-failure`.
- [x] 4.2 Add the built-in known 512 KiB PS1 BIOS table in
  `src/emulator/bios_info.h` / `bios_info.cpp` with MD5 identity,
  model/version description, region, region-check flag, and fast-boot type
  (known PS1 entries are Type 1; PS2 images are out of scope), plus lookup by
  BIOS image. Verify local `roms/SCPH1001.BIN` and `roms/SCPH-102B.BIN` are
  identified and an unknown/corrupt image is rejected.
- [x] 4.3 Update fast-boot patching and launch wiring to require a known BIOS
  hash: patch the shell-copy routine when its pattern matches, otherwise apply
  the same stub at ROM offset `0x18000` for a known Type 1 BIOS; unknown BIOS
  hashes log the fallback and run full boot. Verify fast boot still boots
  Rayman (`SCPH-102B.BIN`) and SotN (`SCPH1001.BIN`), and that an unknown BIOS
  falls back without patching.

## Workflow follow-up

- Archive the change after implementation and verification are complete.
- Verify the archived specs match the implemented behavior.
