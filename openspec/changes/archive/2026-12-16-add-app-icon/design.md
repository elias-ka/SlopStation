# Design

## Context

The project has no executable icon asset today. The Windows build targets
`slopstation` (windowed) and `slopstation_cli` (headless), both defined in
`src/CMakeLists.txt`. The project's C/C++ CMake languages do not include the
Windows resource language, and the release install rules stage only the
binaries, fonts, README, and licenses.

SDL3 on Windows registers its application window class and, when no icon hint
is set, enumerates the executable's `RT_GROUP_ICON` resources and loads the
first icon group as `hIcon` (and lets Windows choose the appropriate small
icon). Embedding the icon as the first icon group therefore covers both the
Explorer executable icon and the window's default icon without changing C++
code.

## Goals / Non-Goals

**Goals:**

- Both Windows emulator executables carry the same multi-size application
  icon and need no external icon file at runtime.
- Keep the asset and build wiring small and local to `src/app` and
  `src/CMakeLists.txt`.

**Non-Goals:**

- Icons for auxiliary tools or test executables.
- Linux desktop entries, installed hicolor icons, or an explicit
  `SDL_SetWindowIcon` call.
- Changing the emulator core or any runtime behavior.

## Decisions

### Icon asset

`src/app/slopstation.ico` holds nine 32-bit RGBA images at 16, 20, 24, 32, 40,
48, 64, 128, and 256 pixels. The artwork is a blue `S` on a dark rounded-square
background matching the shell's dark grey-blue theme, rendered at high
resolution and downsampled per size for crisp small frames. The 256-pixel
frame is PNG-compressed inside the ICO; the smaller frames are uncompressed
BMP entries.

### Resource script and CMake wiring

`src/app/slopstation.rc` contains a single icon resource:

```rc
1 ICON "slopstation.ico"
```

The resource ID is numeric `1` so `rc.exe` does not depend on any Windows
header defining a symbolic ID, and the icon is the first (and only) icon group
in either executable. `src/CMakeLists.txt` calls `enable_language(RC)` inside
the existing `if(WIN32)` block and adds `app/slopstation.rc` with
`target_sources` to `slopstation` and `slopstation_cli` only. Non-Windows
builds do not enable the resource compiler or reference the resource script.

### Archive behavior

The install rules are unchanged: the ICO and RC are build inputs, not staged
files. Windows stores the resource inside the PE image, so the unpacked
release archive gets the icon with no extra file and no spec change to the
archive file list beyond the new requirement.

## Risks / Trade-offs

- [The icon is duplicated into both emulator executables, adding about 58 KB
  uncompressed source/download size] -> Accepted: the compressed image cost is
  small, and both emulator binaries present the same identity in Explorer.
- [The `.ico` is a binary committed asset with no reproducible generator in the
  repo] -> Accepted for now: the source artwork is simple and stable; a
  generator can be added if the mark needs regular iteration.
