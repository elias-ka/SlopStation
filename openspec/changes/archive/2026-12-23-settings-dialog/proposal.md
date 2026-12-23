# Proposal

## Why

Settings are currently split across a top-level `Settings` menu with nested
submenus. The submenus are wide, cramped, and mix labels, controls, and buttons
in menu popups, which makes the launcher's configuration hard to scan. The
launcher should keep media selection in the main menu and present settings in
one dedicated dialog with clear category navigation.

## What Changes

- Move the settings entry point into the `SlopStation` menu as `Settings...`,
  available in the launcher and while a game runs, and remove the top-level
  `Settings` menu from the menu bar.
- Open a modal `Settings` dialog with the settings categories listed on the
  left (`Video`, `Audio`, `Emulation`, `Memory Cards`, `Controllers`) and the
  selected category's content on the right in labeled rows.
- Preserve every existing setting, control, live-apply rule, next-boot lock,
  and persistence path; only the presentation and navigation change.
- Reduce the shell theme's corner rounding to a subtle 2 px across windows,
  children, frames, popups, scrollbars, tabs, menu items, and selectables while
  keeping the settings pill toggles fully rounded.
- Keep the existing memory-card selection, controller assignment/swap, Analog,
  and Rumble commands working from the dialog.
- Update `docs/launcher.md` and the `platform/app-shell` specification.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `platform/app-shell`: replaces the top-level `Settings` menu with a
  `Settings...` command in the `SlopStation` menu that opens a category-based
  Settings dialog, and updates controller settings references to that dialog.

## Impact

- `src/app/ui.cpp`: menu entry, dialog layout, category pages, and row helpers.
- `openspec/specs/platform/app-shell/spec.md`: menu and settings-dialog
  requirements.
- `docs/launcher.md`: menu and settings-dialog documentation.

The emulator, options parser, settings file format, and headless CLI are
unchanged.
