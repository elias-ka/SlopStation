# Tasks

- [x] 1. Split SIO0 CTRL bit 6 port reset from full machine reset so attached
  controller configuration/mode state survives.
- [x] 2. Preserve controller state while clearing port registers and aborting
  packet framing; keep machine reset resetting controllers.
- [x] 3. Add a regression test for config mode, analog mode, lock, actuator map,
  and config-mode ID across CTRL bit 6.
- [x] 4. Verify Spyro the Dragon enters gameplay without auto-pausing and that
  Start/Continue resumes from the pause menu.
- [x] 5. Run the full slopstation ctest set and the PeterLemon CPU suite.
