# Design

## Context

See `proposal.md`. The shell's `ui_frame` currently draws a top-level menu bar
with `SlopStation`, `Settings`, and `Help`. The `Settings` menu contains nested
`Video`, `Audio`, `Emulation`, `Memory Cards`, and `Controllers` submenus built
from `toggle_item`, `combo_row`, `slider_row`, and controller/card rows. The
underlying `Options` fields and `UiCommand` requests already define all live
application and persistence behavior, so they do not need to change.

## Goals / Non-Goals

**Goals:**

- Make settings discoverable from the main `SlopStation` menu in every state.
- Present all settings categories in one modal dialog with category navigation
  on the left and settings in labeled rows on the right.
- Reuse the existing command, locking, and save paths unchanged.
- Keep the dark grey theme, toggle switches, compact rows, and scaling
  behavior while reducing corner rounding across the shell.

**Non-Goals:**

- Adding new settings, changing defaults, or altering `slopstation.ini`.
- Changing emulator behavior or the headless CLI.
- Replacing the file dialogs or recent-media launcher UI.

## Decisions

### Entry point and dialog state

`Ui` gains `settings_open` (a one-frame request to open the popup) and
`settings_page` (the selected category index). `ui_frame` adds a
`Settings...` item to the `SlopStation` menu after the state-specific commands
and before `Quit`; it applies in both the launcher and running states. The
top-level `Settings` menu is removed. `draw_settings` opens the modal
`Settings##dialog` popup with `OpenPopup` and draws it after the launcher, so
it overlays both the launcher and a running game.

The dialog uses a fixed size scaled by `FontScaleMain`, centered on the main
viewport with `ImGuiCond_Appearing`. A semibold title row is followed by two
bordered child windows: the left navigation child is a fixed 170 px (scaled)
column listing the five categories, and the right content child takes the
remaining width. Selecting a category only changes `ui->settings_page`; the
settings themselves stay in `Options` and `UiCommand`, so switching pages has
no side effects. A footer shows the automatic-save note and a right-aligned
`Close` button.

### Category pages and rows

The existing helpers are reused or adapted:

- `toggle_item` remains the pill-toggle row used by booleans.
- `begin_control_row` splits into `begin_control_row_width` plus a default
  width wrapper, so the `Controllers` page can keep wider controller combos
  while other combo/slider rows use the standard width.
- `window_size_item`, `region_item`, `jit_item`, `fastmem_item`, and
  `volume_item` are reused unchanged.
- `controller_port_row` now places the port label on the left and the assigned
  controller combo on the right, followed by the `Analog` toggle; connected
  controllers are listed in a two-column table with their port assignment.
- Memory cards use a three-column row table (`Slot`, `Image`, `Select...`) with
  the path shortened via `path_short_label` and shown in full in a hover
  tooltip.
- Locked pages show `Changes on this page apply on next boot.` above their
  rows while a game runs, preserving the prior next-boot note.

`path_short_label` is a rename/generalization of `recent_short_label` with a
caller-supplied character limit; recent media continues to use 48 characters.

### Subtle corner rounding

`ui_apply_style` sets all rounding radii (`Window`, `Child`, `Frame`, `Popup`,
`Scrollbar`, `Grab`, `Tab`, `MenuItem`, and `Selectable`) to 2 px, replacing the
previous 4-6 px theme-wide rounding. `draw_pill` keeps its half-height track
radius and circular knob, so settings toggles remain fully rounded pills.

## Risks / Trade-offs

- **Fixed dialog size on very small windows**: the modal can exceed a tiny
  window; it is centered and the content child can scroll vertically. Normal
  desktop sizes are covered by the scaled 720x460 layout.
- **No behavioral change**: all edits stay in `ui.cpp`; `main.cpp` still
  applies settings through the same `UiCommand` flags.
