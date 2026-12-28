# Tasks

## 1. Platform directory listing and BIOS scanning

- [x] 1.1 Add `os_list_files(Arena*, Str directory, Str** out_names, u32* out_count)`
  to `src/core/base.h`, with Win32 (`FindFirstFileW`/`FindNextFileW`) and POSIX
  (`opendir`/`readdir`/`stat`) implementations returning bare regular-file
  names allocated in the arena and skipping `.`, `..`, and subdirectories.
  Verify with `cmake --build --preset x64-windows-rel`.
- [x] 1.2 Add `src/platform/bios_scan.h` and `bios_scan.cpp` with
  `bios_find_in_directory` / `bios_find_beside_executable`, filtering exact
  512 KiB regular files and sorting candidate names; add the source to
  `src/CMakeLists.txt`. Verify with a host-layer test in `src/tests/test_base.cpp`
  that creates 512 KiB and differently sized files in a temporary directory and
  checks the found list, sorting, and ignored files; run
  `ctest --test-dir out/build/x64-windows -R slopstation_base --output-on-failure`.

## 2. Launcher integration and documentation

- [x] 2.1 Wire the executable-directory scan into the windowed application:
  store the `BiosFileList` in `App`, expose it through `UiModel`, render the
  selectable local BIOS entries in the launcher with a filename and full-path
  tooltip, and handle selection in `app_apply_commands` through
  `app_set_media(MediaKind::Bios, path)` without auto-selection. Verify the
  application builds and starts with a BIOS copied beside the executable, and
  that the existing settings/removal behavior is unchanged.
- [x] 2.2 Update `docs/launcher.md` to describe BIOS files found beside the
  executable, their 512 KiB filter, and that selecting one fills the BIOS row
  like the file dialog without auto-selecting on startup.
