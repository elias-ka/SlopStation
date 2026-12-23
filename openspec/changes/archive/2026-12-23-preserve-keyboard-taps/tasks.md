# Tasks

## 1. Preserve keyboard press edges in published snapshots

- [x] 1.1 In `src/app/frontend_sdl.cpp`, refactor the keyboard scancode mapping
  into one table, add bounded per-key latch deadlines to `Frontend`, record
  non-repeat mapped `SDL_EVENT_KEY_DOWN` edges during event drain, union
  unexpired latches in `frontend_keyboard_buttons`, and clear latches on shell
  keyboard capture, `frontend_reset_pad_feedback`, and `frontend_stop_worker`.
  Verify with `cmake --build --preset x64-windows-rel`.
- [x] 1.2 Run `ctest --test-dir out/build/x64-windows -R slopstation
  --output-on-failure`; verify all registered tests pass.
