# Proposal

## Why

Window presentation controls and live emulation readouts are buried in the
Settings dialog or an optional window-title line. Users expect F11 for
fullscreen, Ctrl +/- for stepping the window size, and a persistent bottom bar
showing performance and quick audio controls while the launcher or a game is
visible. The frame-stats readout no longer belongs in the window title.

## What Changes

- Add shell keyboard shortcuts: `F11` toggles fullscreen and `Ctrl +` / `Ctrl -`
  step the window size one whole multiple at a time within the display's usable
  scale range.
- Route fullscreen shortcuts through the existing fullscreen setting so they
  apply live and persist; route window-size steps through the existing one-shot
  window scale request so they resize immediately without becoming a saved
  setting.
- Add a bottom status bar visible in the launcher and while a game runs or is
  paused, showing live fps, ms/frame, and audio queue depth.
- Add audio controls to the status bar: a Mute/Unmute button and a volume
  slider wired to the existing audio enabled/volume settings (live and
  persisted).
- Remove the frame-stats readout from the window title, including the
  `Frame stats in title` toggle, `--stats` option, and `[video] stats` key.
- Update the About controls list and `docs/launcher.md`.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `platform/app-shell`: adds window keyboard shortcuts, a bottom status bar
  with live performance readouts and live audio controls, and keeps the window
  title free of frame stats.

## Impact

- `src/app/frontend_sdl.h`, `src/app/frontend_sdl.cpp`: scale range query and
  always-updated performance stats for the shell; title readout removed.
- `src/app/ui.h`, `src/app/ui.cpp`: shortcut handling, status bar drawing, and
  audio controls/metrics in the UI model.
- `src/app/main.cpp`: supplies frontend scale range and performance stats to
  the UI; removes title-stats wiring.
- `src/platform/options.h`, `src/platform/options.cpp`,
  `src/platform/settings.cpp`: removes `--stats` and the `[video] stats` key.
- `docs/launcher.md` and `openspec/specs/platform/app-shell/spec.md`.
