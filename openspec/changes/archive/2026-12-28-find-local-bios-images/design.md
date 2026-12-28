# Design

## Context

See `proposal.md` - Why. The windowed application keeps its settings beside
the executable (`settings_default_path` uses `os_executable_dir`), and the
launcher currently selects a BIOS only through the host file dialog
(`app_open_dialog` / `MediaKind::Bios`). Core file helpers expose existence,
size, and mapping operations but no directory enumeration.

## Goals / Non-Goals

**Goals:**

- Enumerate regular files in the executable directory without heap allocation
  outside arena helpers.
- Filter to the 512 KiB BIOS size SlopStation accepts and present sorted
  candidates in the launcher.
- Reuse the existing `app_set_media` persistence path when a candidate is
  selected.

**Non-Goals:**

- Auto-selecting a BIOS or changing the existing removal behavior.
- Scanning discs, executables, BIOS hash tables, or PS2/PS3 BIOS sizes.
- Adding discovery to the headless CLI or reading settings from the CLI.
- Recursive directory search.

## Decisions

### Add OS directory enumeration to the core platform layer

Add `os_list_files(Arena*, Str directory, Str** out_names, u32* out_count)` in
`base.h`, implemented with `FindFirstFileW`/`FindNextFileW` in
`win32_base.cpp` and `opendir`/`readdir` plus `stat` in `posix_base.cpp`.
It returns bare UTF-8 file names directly inside the directory, skipping `.`,
`..`, and subdirectories. Names and their array are arena-owned. A two-pass
enumeration counts entries before allocating the contiguous array; no
general-purpose heap allocation enters the core.

### Scan BIOS candidates in the host layer

Add `src/platform/bios_scan.*` with:

```text
struct BiosFile { Str name; Str path; };
struct BiosFileList { BiosFile* entries; u32 count; };
void bios_find_in_directory(Arena* arena, Str directory, BiosFileList* out);
void bios_find_beside_executable(Arena* arena, BiosFileList* out);
```

`bios_find_in_directory` lists regular files, keeps those whose size equals
`BUS_BIOS_SIZE` (512 KiB), allocates the candidate array in the caller's
persistent arena, joins each full path with `str_join`, and insertion-sorts by
name with `str_compare` for deterministic UI order. `bios_find_beside_executable`
obtains the directory from `os_executable_dir` and delegates to it. Temporary
path probes use `ScratchGuard` so only the final candidates persist.

Alternative considered: hard-code the executable directory inside the scanner.
Rejected because a directory-taking helper is directly testable in
`slopstation_test` and reusable.

Alternative considered: auto-select the first discovered BIOS. Rejected because
the app-shell spec requires a removed BIOS selection to stay empty on the next
run, and a user with multiple regional BIOS files should choose explicitly.

### Present candidates in the launcher

Extend `UiModel` with a `BiosFileList const*` and `UiCommand` with a selected
candidate index. The launcher renders a `BIOS beside executable` section with
one selectable entry per candidate (filename shown, full path tooltip). On
selection, `main.cpp` calls `app_set_media(app, MediaKind::Bios, path)`, which
clones the path and marks settings dirty through the existing path. The scan
runs once at application startup after the arena is created; the last selected
BIOS is shown normally in the BIOS row, so no state is added to the emulator or
settings file format.

## Risks / Trade-offs

- **Directory order varies by filesystem** → insertion-sort candidates by name
  for stable presentation.
- **Startup scan only** → files added while the application is open appear on
  the next run; acceptable for a launcher-side convenience and avoids
  rescanning every frame.
- **Any 512 KiB regular file is offered** → SlopStation already accepts any
  512 KiB file as a BIOS (`load_bios` size check), matching the filter; boot
  still reports an invalid image if a chosen file is malformed.
- **No auto-selection** → requires one click when a local BIOS exists, but
  preserves the documented removal behavior.

## Migration Plan

No settings or data migration. Rollback removes the directory helper, scanner,
and launcher section; existing BIOS dialog and settings paths are unchanged.

## Open Questions

None.
