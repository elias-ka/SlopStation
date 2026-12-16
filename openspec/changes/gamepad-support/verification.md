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
- BIOS headless boot reached the shell with both SIO0 ports populated; the
  deterministic register/protocol behavior is covered by the temporary harness
  above.

## Not executed in this environment

No physical gamepads, rumble-capable controller, or controller-driven game
session were available, and the interactive window could not be driven through
mouse/keyboard UI flows. Therefore the following end-to-end manual observations
remain pending for a machine with controllers: real device button/stick/trigger
feel and deadzone behavior, BIOS/game analog-mode interaction and two-player
gameplay, physical hotplug/unplug and controller swap/persistence clicks in
`Settings > Controllers`, live Analog/Rumble UI toggling, and checking actual
controller rumble motors. Task 4.3 remains unchecked for these items.
