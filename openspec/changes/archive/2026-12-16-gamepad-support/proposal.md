# Proposal

## Why

The windowed application can only be played with the keyboard, and the emulated
pad is digital-only: it never sends analog inputs or drives vibration. Many
PlayStation games expect an analog controller, and two-player games need two
independent pads. SDL3 is already linked into the windowed app, and the
SDL_GameControllerDB mapping file covers the wide range of PC gamepads that
players use, including pads without built-in SDL mappings.

## What Changes

- The windowed application opens up to two SDL gamepads and feeds them to the
  two SIO0 controller ports independently. Keyboard input remains unioned into
  port 1. Hotplug, device assignment, and a persisted `Settings > Controllers`
  section let the player choose which gamepad is player 1 and which is player 2.
- Gamepads are mapped by physical position (SDL South/East/West/North to
  Cross/Circle/Square/Triangle, and so on), regardless of the vendor's printed
  glyphs. Analog sticks and trigger axes feed the emulated DualShock analog
  inputs; trigger axes also produce L2/R2 button bits.
- An optional `gamecontrollerdb.txt` beside the executable is loaded through
  SDL after initialization and before opening devices. SDL's built-in mappings
  remain the fallback when the file is absent or unusable.
- The SIO0 pad becomes a DualShock-class controller per port: digital and analog
  modes, the CTP2.0 configuration commands software uses to identify the pad and
  switch modes, analog read replies, and two-motor rumble output. Both SIO0
  ports are populated when a session launches.
- `Settings > Controllers` adds per-port Analog toggles (the equivalent of the
  pad's Analog button, needed by games that never enter analog mode themselves)
  and a Rumble toggle.
- Controller input keeps the existing zero-buffer crossing from the event pump
  to the worker: a gamepad event wakes the pump and the newest state is
  published immediately for the next controller poll. No input queue, frame
  latch, or presentation dependency is added.

### Out of scope

- DualShock 2 analog face buttons (commands `40h`, `41h`, `4Fh`).
- Multi-tap, more than two players, and non-pad controller classes (lightguns,
  mice, neGcon, dance mats, keyboards).
- Config-mode watchdog timing and analog-mode LED behavior beyond the ID byte.
- Custom button remapping or a mapping editor; the positional layout is fixed.
- Gamepad input in headless CLI, benchmark, and test-runner builds.
- Shipping or downloading `gamecontrollerdb.txt` automatically; it is an
  optional user-supplied file.

## Capabilities

### New Capabilities

- `platform/gamepad-input`: SDL3 gamepad discovery and hotplug, two device slots
  mapped to SIO0 ports, SDL_GameControllerDB loading, positional button and
  analog-stick mapping, keyboard union, analog-mode requests, rumble delivery,
  and low-latency sampling.

### Modified Capabilities

- `emulator/sio0`: DualShock digital/analog/config protocol, analog reply
  bytes, per-port host input snapshots, rumble decoding and output, both ports
  populated, and power-on/reset controller state.
- `platform/app-shell`: `Settings > Controllers` UI, per-port device assignment,
  Analog and Rumble controls, live application, and persistence in
  `slopstation.ini`.
- `platform/host-loop`: controller snapshots become per-port full pad states
  sampled from both keyboard and gamepad events without adding latency.

## Impact

- Hardware protocol: `src/emulator/pad.h`, `src/emulator/sio0.{h,cpp}`,
  `src/emulator/machine.{h,cpp}`. Hardware behavior follows
  `ps1_docs/sio/controllersandmemorycards/controllers-standard-digital-analog-controllers.md`,
  `controllers-communication-sequence.md`, `controllers-configuration-commands.md`,
  and `controllers-vibration-rumble-control.md`.
- Host boundary: `src/platform/launch.{h,cpp}`, `src/platform/session.*` as
  needed for the richer pad callbacks, and `src/platform/options.{h,cpp}` /
  `settings.{h,cpp}` for controller settings.
- Windowed frontend: `src/app/frontend_sdl.{h,cpp}`, `src/app/main.cpp`,
  `src/app/ui.{h,cpp}`. SDL gamepad handles and mapping files are non-arena
  resources owned by the frontend; snapshots and settings views stay
  arena-owned.
- Tooling/tests: `src/tools/benchmark.cpp` adapts to the per-port pad callback;
  `src/platform/debug_state_schema.inc` is regenerated for the new `Pad` fields.
  SIO0 protocol behavior is validated with the test-ROM/BIOS/game workflow per
  the project's hardware validation rules.
- Dependencies: none new. SDL3 is already fetched by the windowed target, and
  `gamecontrollerdb.txt` is optional at runtime.
