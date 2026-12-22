# Design

## Context

See `proposal.md` for motivation and the spec deltas for observable behavior.

Current boot path and integration points:

- `launch_prepare` reads the 512 KiB BIOS into the persistent arena as a
  read-only `Str`, mounts the disc, selects the console region, and builds
  `MachineConfig` (`src/platform/launch.cpp`).
- `machine_create` copies the BIOS into `bios_ram` (guest-window memory or an
  arena allocation) and then calls `bus_init` and `code_cache_init`
  (`src/emulator/machine.cpp`). `machine_reset` resets RAM and devices but
  leaves `bios_ram` untouched, so a patched BIOS survives Reset.
- Disc boot leaves `sideload_pending` false. The BIOS kernel copies the
  shell/intro image from `BFC18000h` to `80030000h` and jumps to it; the shell
  shows the SCE logo, license screen, and loads `SYSTEM.CNF` and the boot
  executable (`ps1_docs/kernelbios/memory-map.md`,
  `ps1_docs/kernelbios/overview.md`, `ps1_docs/kernelbios/patches.md`).
- `--exe` uses the existing `80030000h` sideload hook and never runs the shell.
- Options, settings, and UI are shared host code (`src/platform/options.*`,
  `src/platform/settings.*`, `src/app/ui.*`, `src/app/main.cpp`).

## Goals / Non-Goals

**Goals:**

- Skip the shell only when the opt-in fast-boot setting is on and a disc is
  booting without a host PS-EXE.
- Keep the BIOS file on disk untouched; patch only this run's in-memory copy.
- Keep the boot path deterministic and independent of CPU execution mode
  (scheduled, precise, JIT, debugger) by keeping the change in guest code.
- Preserve the existing full-boot path as the default and provide a safe
  fallback for unrecognized BIOS images.

**Non-Goals:**

- Host-side disc parsing or PS-EXE sideloading for disc games.
- Auto-forcing fast boot on region mismatches or building a known-BIOS
  capability database.
- New GPU/SPU/CD-ROM compatibility shims or presentation fast-forwarding.
- Supporting BIOS images larger than the 512 KiB PS1 image already required.

## Decisions

### Patch the in-memory BIOS shell-launch routine

Use the boot code's own return path instead of a host-side jump. In
`machine_create` the kernel bootstrap copies the shell image and calls the
shell at `80030000h`; the routine that performs that copy launches with a
recognizable prologue and ends by calling into the shell. Replace that routine
in the in-memory BIOS with five instructions:

```text
lui  at, 0x1F80
lui  t2, 0x0300
sw   t2, 0x1814(at)    ; GP1(03h)=0: display enable
jr   ra               ; return to the kernel bootstrap caller
nop
```

The display-enable command follows
`ps1_docs/gpu/display-control-commands-gp1.md`. Returning from the launch
routine skips copying and running the shell; the kernel bootstrap's normal
continuation performs the disc boot. Because the patch is executed as guest
code, it behaves identically under the interpreter, JIT, precise stepping, and
attached debuggers.

Locate the routine by exact byte-pattern search on the ROM image rather than a
fixed file offset alone. Both local reference BIOS images (`SCPH1001.BIN` and
`SCPH-102B.BIN`) contain the same shell-launch pattern at ROM offset `0x6FF0`;
the pattern binds the stack frame, the `BFC18000h`/length immediates, and the
copy call (`ps1_docs/kernelbios/memory-map.md`).

Before patching, identify the 512 KiB image by MD5 against a built-in table of
known PS1 BIOS entries (model/version description, version, region, region-check
flag, fast-boot type, MD5). Every supported PS1 entry is Type 1. For a known
Type 1 BIOS, patch the shell-copy routine when the pattern is present; if the
pattern is absent, patch the shell image entry at ROM offset `0x18000` (the
image copied to `80030000h` before the `jalr`). This fallback is only
applied to a hash-identified Type 1 BIOS. An unknown hash is never patched and
falls back to the full boot with a log message. Non-512 KiB images are already
rejected by `load_bios` and are not in the table.

Alternative considered: intercept `pc == 80030000h` in `session_run`, pop `ra`,
and enable the display from the host. Rejected because it depends on watch
handling in each execution mode, duplicates the guest stub in host code, and
is a boot shim rather than a guest-visible patch.

Alternative considered: host-parse the disc and sideload the boot executable at
`80030000h`. Rejected because the disc-boot spec requires the guest to read
the disc through the CD-ROM device and the host must not resolve the disc
filesystem.

### Keep the patch policy in the launch layer

Add a small emulator-side helper that scans a BIOS image for the shell-launch
pattern and patches a mutable copy in place. `launch_prepare` applies the
policy:

1. Fast boot is eligible only when `fast_boot` is enabled, a disc is mounted,
   no host `--exe` is present, and a BIOS image was loaded.
2. Scan the original read-only BIOS bytes. If the pattern is absent, keep the
   original BIOS and log that fast boot is unavailable.
3. If present, allocate a 512 KiB copy in the launch persistent arena, copy the
   BIOS, apply the five-instruction patch to the copy, and point
   `MachineConfig.bios` at the patched copy. `region_from_bios` already runs
   before this and the patch does not touch the version string at `0x7FF32`,
   so region detection is unaffected.

Data layout and lifetime:

- Original BIOS: persistent launch arena, existing lifetime.
- Known BIOS table: immutable static data in `src/emulator/bios_info.cpp`;
  MD5 lookup allocates nothing and returns a pointer to a static entry.
- MD5 helper: small foundation routine in `src/core/md5.*`, no allocation.
- Patched copy: 512 KiB in the same persistent launch arena, allocated only
  when fast boot succeeds; freed when `launch_finish` destroys the arena.
- `machine_create` copies the selected image into `bios_ram` as before; no new
  machine field or cache invalidation is needed because patching happens
  before the machine exists.
- `machine_reset` leaves `bios_ram` intact, so Reset repeats the fast-boot boot
  with the same patch.

Alternative considered: allocate the copy inside `machine_create` and patch
after the BIOS copy. Rejected because it puts host boot policy and fallback
reporting inside the emulator and complicates `MachineConfig` with another
mode flag.

### Make fast boot a boot-time emulation setting

Add `bool fast_boot = false` to `Options`:

- `options_parse` accepts `--fast-boot` and `--no-fast-boot` for both
  frontends; the last flag wins. Both help texts list the options.
- The windowed settings loader/saver maps `[emulation] fast_boot` to the
  option with the existing boolean parser and writer; an unparseable value
  follows the existing warning/default path.
- `Settings > Emulation` adds a `Fast boot` toggle using the existing `locked`
  flag so it is disabled and labelled "Applies on next boot" while a machine
  runs, matching region/JIT/cache.
- `app_sync_saved_options` copies `fast_boot` from `options` to
  `saved_options` so toggling persists immediately.

The default remains off, so existing full-boot runs and specs remain the
unmarked path unless the user opts in.

### Region handling

`launch_prepare` already chooses the console region from `--region`, then the
disc license, then the BIOS version. Fast boot leaves that selection unchanged
and skips the shell's license/region check by not running the shell. Full boot
keeps the real shell behavior. Do not add automatic fast boot on mismatch:
that requires BIOS capability metadata and is a separate product decision.

## Risks / Trade-offs

- **Pattern match fails on some known PS1 BIOS revisions** → Known Type 1
  BIOSes use the `0x18000` shell-entry fallback; unknown hashes still fall back
  to the full shell boot and are never patched.
- **Built-in BIOS table completeness** → The table covers the known 512 KiB PS1
  BIOS model/version set; a hash outside the table is treated as unknown and
  falls back to full boot.
- **Skipping the shell omits shell-initialized state** → The shell normally
  initializes some device state (for example SPU reverb buffers and display
  setup). Test representative PAL/NTSC discs and only add documented device
  initialization if a specific game exposes a real dependency; avoid
  game-specific shims.
- **Skipping the shell also skips license/region rejection** → This is the
  intended opt-in behavior; console region selection is still explicit and
  reset of the setting restores full boot.
- **Debug/introspection assumptions** → `--break-at-entry` currently arms on
  the first PC in main RAM; verify fast boot still stops at the game entry and
  adjust the detection only if needed. The `80030000h` watch is simply never
  reached by fast boot.
- **Patched BIOS changes guest-visible ROM** → Accepted only when the user
  enables fast boot; the file on disk is never modified and full boot is the
  default.

## Migration Plan

No data or settings migration: `fast_boot` defaults to false and missing keys
mean off. Rollback is removing the setting wiring and the patch helper; the
full-boot path is untouched when the setting is off.

## Open Questions

None blocking.
