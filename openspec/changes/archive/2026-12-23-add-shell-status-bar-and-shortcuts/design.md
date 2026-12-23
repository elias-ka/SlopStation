# Design

## Context

See `proposal.md`. `frontend_sdl.cpp` owns the SDL window, current base-image
output size, window sizing, fullscreen, volume, and the frame-rate stats loop
that previously only ran when the window-title stats option was enabled.
`ui_frame` renders the main menu bar, launcher, Settings dialog, and About
dialog from a `UiModel`/`UiCommand` pair; `main.cpp` bridges frontend and UI and
applies commands live plus through the existing coalesced settings save.

## Goals / Non-Goals

**Goals:**

- Make F11 toggle fullscreen in every state, matching the Settings toggle.
- Make Ctrl +/- resize the window to the next/previous whole multiple relative
  to what the window currently shows, bounded by the display's fit limit.
- Show live fps, frame time, and audio ms in a bottom bar always, plus mute and
  volume controls that change the running audio and persist.
- Keep the windows/launcher clear of the status bar, preserve the existing
  one-shot window-size rule, and keep the window title free of frame stats.

**Non-Goals:**

- Changing the emulator core, audio mixer, or other CLI options.
- Reintroducing a title readout behind a setting.

## Decisions

### Frontend helpers for scale range and performance stats

`frontend_sdl.h` adds a plain `FrontendScaleRange { u32 current; u32 limit; }`
and `FrontendScaleRange frontend_scale_range(Frontend*)`: `limit` comes from
`frontend_fit_scale(output_width, output_height, 0)` and `current` is the
largest whole multiple matching the current window size (clamped to 1..limit).
`UiModel` carries both values from `main.cpp`, so Ctrl +/- steps from the real
current size even after the user drags the window or chooses Fit desktop.

`frontend_stats_tick` always computes fps, ms/frame, and audio queue depth every
500 ms and stores them in frontend fields exposed by
`frontend_performance_stats`, which `main.cpp` copies into `UiModel` each frame.
The title stats feature is removed: `Options.stats`, `--stats`, the `[video]
stats` key, `frontend_stats_enable`, and the title-updating path in
`frontend_stats_tick` are all gone. Window titles remain exactly
`SlopStation <version>` or `SlopStation <version> | <game title>`.

### Shortcuts in the shell UI frame

`ui_frame` checks `ImGui::IsKeyPressed` with repeat disabled before drawing:
F11 flips `options->fullscreen` and sets `settings_changed`; Ctrl+Equal /
Ctrl+KeypadAdd and Ctrl+Minus / Ctrl+KeypadSubtract compute the next scale from
the model's current/limit values, update `ui->window_size_current` so the
Window Size dropdown stays coherent, and set `window_scale_request` when the
step changes the scale. `main.cpp` already applies both command fields: live
fullscreen persistence and one-shot `frontend_set_scale`. Keys are not in the
gamepad keyboard mapping, so they do not create controller presses.

### Bottom status bar

`draw_status_bar` draws a fixed-height, non-saved ImGui window pinned to the
bottom of the viewport, with style-scaled height and compact padding. The
launcher window subtracts that height so no launcher content sits underneath.
The bar shows `fps`, `ms/frame`, and `audio ... ms` on the left; on the right it
places a Mute/Unmute button (toggling `options->no_audio`) and a percentage
volume slider (editing `options->volume`), both setting `settings_changed` so
`main.cpp` applies live audio gain and persists through `slopstation.ini`.
It is drawn before the modal dialogs so modal dimming covers it.

## Risks / Trade-offs

- **Stats sample rate**: readouts update at the existing 500 ms cadence; the
  bar is informational rather than per-frame. The status bar is redrawn by the
  shell whenever frames present, and its values remain at zero before a game
  publishes frames.
- **Window-size shortcuts are one-shot**: they reuse the existing scale request
  path and never write a scale setting, preserving the twitch-free saved
  geometry behavior.
- **Removed `--stats` / `stats=`**: old ini files simply ignore the now-unknown
  key, matching the existing unknown-key policy; `--stats` is no longer
  accepted by the app parser.
