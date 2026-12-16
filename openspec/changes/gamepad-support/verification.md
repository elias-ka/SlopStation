# Verification notes

## Automated checks run

- Full Windows preset build: `cmake --build --preset x64-windows-rel` succeeded
  for all targets.
- Headless-core build: configured and built a separate out-of-tree tree with
  `-DSLOPSTATION_BUILD_SDL=OFF`; all core, host, CLI, benchmark, and test
  targets compiled and linked without SDL.
- Unit/integration suites: `ctest --test-dir out/build/x64-windows -R
  slopstation --output-on-failure` passed 22/22 registered tests, including
  `slopstation_base` (new controller identity/rumble round-trip and damaged-value
  warning checks), JaCzekanski, PeterLemon, GPU, amidog CPU, and SPU suites.
  `slopstation_test_peterlemon --manifest roms/tests/peterlemon_cpu_tests.txt`
  also reported 29/29 passed.
- Debug schema: `python tools/gen_debug_state.py --check` reported the generated
  schema up to date.
- Change validation: `openspec validate gamepad-support --strict` passed.
- Core SIO0 verification harness (temporary, outside the repository) exercised
  `Machine` with both host callback directions: independent port 1/2 digital
  polls, analog-mode generation toggle and 9-byte reply, configuration enter/
  query-model/mode-set/lock/actuator-align/exit commands, legacy single-motor
  rumble, mapped two-motor rumble, zero-motor stop, and reset-to-digital state.
  Result: all checks passed.
- Windowed startup checks: `slopstation.exe --no-audio` stayed running with no
  gamepad attached. A malformed `gamecontrollerdb.txt` beside the executable
  logged `could not load controller mappings ... no mappings found` and the app
  continued; a valid one-line mapping file logged `loaded 1 controller
  mappings`; an absent file logged nothing.
- Frontend virtual-gamepad harness (temporary, outside the repository, linked
  against the built `frontend_sdl.cpp.obj`): attached SDL virtual gamepads and
  drove the real windowed frontend event loop. Verified face-button positional
  mapping, D-pad, trigger half-travel threshold, analog stick endpoints, digital
  left-stick D-pad fallback and its suppression in analog mode, independent
  port 1/2 input, identical-port assignment swap, detach-to-None neutral state,
  third-pad fill of a freed port, unplug leaving the surviving pad on its port,
  feedback mode/status round trip, analog request generation, and input
  continuity while rumble output is active.
- BIOS headless boot reached the shell with both SIO0 ports populated; the
  deterministic register/protocol behavior is covered by the temporary harness
  above.

## Not executed in this environment

No physical gamepads, rumble-capable controller, or controller-driven game
session were available, and the interactive window could not be driven through
mouse/keyboard UI flows. The virtual-gamepad harness covers the frontend
mapping and assignment paths that would otherwise need hardware, but the true
end-to-end hardware observations still need a controller-equipped machine:
real device deadzone feel, BIOS/game analog-mode interaction and two-player
gameplay, physical hotplug/unplug and `Settings > Controllers` click-through,
live Analog/Rumble menu toggling, and actual controller rumble motors. Task 4.3
remains unchecked for these items.
