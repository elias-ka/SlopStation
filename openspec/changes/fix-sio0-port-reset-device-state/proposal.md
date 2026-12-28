# Proposal

## Why

Spyro the Dragon writes SIO0 CTRL bit 6 (INTRST) before every controller
packet while probing the DualShock in configuration mode. On hardware that
resets the console-side SIO0 port (registers, transfer, packet framing) but not
the attached controller, which keeps its configuration mode, analog/digital
mode, lock, actuator map, and rumble state. The emulator routed CTRL bit 6 to
`sio0_reset`, which also reset the controller state. Every probe lost config
mode, so the game never completed controller detection and immediately opened
its pause menu in game.

## What Changes

- Add an SIO0 port-reset path for CTRL bit 6 that clears MODE/CTRL/BAUD,
  aborts the transfer, clears the pending interrupt window, and resets packet
  framing/card protocol state without resetting the attached controller.
- Keep machine power/reset calling full `sio0_reset` to reset controllers and
  memory-card protocol.
- Add a regression test that enters controller configuration mode, resets the
  SIO0 port through CTRL bit 6, and verifies controller config/analog/lock/
  actuator state and the config-mode `F3h` ID survive.

## Capabilities

### New Capabilities

- (none)

### Modified Capabilities

- `emulator/sio0`: CTRL bit 6 resets the console-side port without resetting
  the attached controller; controller reset is a machine reset/power cycle.

## Impact

- `src/emulator/sio0.cpp`
- `src/tests/test_devices.cpp`
- `src/tests/test_base.cpp`
- `src/tests/test_cases.h`
