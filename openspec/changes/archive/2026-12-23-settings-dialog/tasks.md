# Tasks

## 1. Settings entry point and dialog

- [x] 1.1 Replace the top-level `Settings` menu with a `Settings...` command in
  the `SlopStation` menu in both launcher and running states in
  `src/app/ui.cpp`, and wire it to a modal `Settings` popup.
- [x] 1.2 Implement the dialog with the five settings categories listed on the
  left and the selected category's controls on the right in labeled rows,
  preserving every existing option, live apply, next-boot lock, card picker,
  controller assignment/swap, Analog, and Rumble command.
- [x] 1.3 Update `docs/launcher.md` and the `platform/app-shell` spec delta for
  the `SlopStation > Settings...` entry point and settings dialog.
- [x] 1.4 Reduce theme corner rounding to 2 px across ImGui styles while
  keeping the settings pill toggles fully rounded.

## 2. Verification

- [x] 2.1 Build the windowed target with
  `cmake --build --preset x64-windows-rel`.
- [x] 2.2 Visually verify the launcher menu shows `Settings...`, the dialog
  opens centered with categories on the left and rows on the right, every
  category page renders without clipped controls, and corners use subtle
  rounding throughout.
- [x] 2.3 Run the existing host tests to confirm no settings/persistence
  regression and archive the change.
