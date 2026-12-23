# Tasks

## 1. Shortcuts

- [x] 1.1 Add `frontend_scale_range` to `frontend_sdl.h/.cpp`, pass the range
  into `UiModel` from `main.cpp`, and handle F11 plus Ctrl +/- in `ui_frame`
  using the existing fullscreen/settings-changed and window-scale-request
  command paths.
- [x] 1.2 Document the shortcuts in `docs/launcher.md` and list them in the
  About controls table.

## 2. Bottom status bar and title stats removal

- [x] 2.1 Make `frontend_stats_tick` always update performance fields, expose
  them through `frontend_performance_stats`, and pass them into `UiModel`.
- [x] 2.2 Draw the bottom status bar in launcher and running states with fps,
  frame time, audio ms, a Mute/Unmute button, and a volume slider wired to the
  existing audio options; reserve its height in the launcher.
- [x] 2.3 Remove the frame-stats readout from the window title, including the
  Settings toggle, `--stats`, the `[video] stats` key, and title updates.
- [x] 2.4 Update `docs/launcher.md` and the `platform/app-shell` spec delta.

## 3. Verification

- [x] 3.1 Build with `cmake --build --preset x64-windows-rel`.
- [x] 3.2 Visually verify the status bar layout and audio controls, check the
  title has no stats, and check F11 / Ctrl +/- behavior.
- [x] 3.3 Run the existing host/CLI/app tests and archive the change.
