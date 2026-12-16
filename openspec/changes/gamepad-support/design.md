# Design

## Context

See `proposal.md` for motivation. The relevant current state:

- SDL3 (3.4.20) is linked only into the windowed target and is confined to
  `src/app/frontend_sdl.cpp`. The main thread owns the window, event pump,
  keyboard state, and presentation; the worker owns the machine and SIO0.
- Controller input today is a single active-low `u16` sampled from the keyboard
  in `frontend_wait`, published through one `SDL_AtomicInt`, and read by one
  `PadInputFn` that both SIO0 ports share.
- `Pad` in `src/emulator/sio0.h` implements only the digital `41h`/`42h`
  protocol. `MachineConfig::pad_present` defaults to `{true, false}`, and
  `launch.cpp` never overrides it, so port 2 has no controller.
- Settings live in `slopstation.ini` beside the executable and are loaded into
  arena-owned `Options`; the shell mutates them through `UiModel`/`UiCommand`
  and `main.cpp` applies live commands. `frontend_sdl.h` is SDL-free so core and
  base sources never depend on the platform window layer.
- `platform/host-loop` already requires controller state to cross as a
  snapshot sampled independently of presentation. Gamepad support must extend
  that path without adding a queue or a frame of delay.

Hardware behavior for the controller is defined by
`ps1_docs/sio/controllersandmemorycards/controllers-standard-digital-analog-controllers.md`,
`controllers-communication-sequence.md`,
`controllers-configuration-commands.md`, and
`controllers-vibration-rumble-control.md`; SIO0 timing remains governed by
`ps1_docs/sio/serialinterfacessio.md`.

## Goals / Non-Goals

**Goals:**

- Emulate a DualShock-class pad per SIO0 port with digital/analog modes,
  CTP2.0 capability/mode/actuator commands, analog reply bytes, and two-motor
  rumble output, with no SDL dependency in the core.
- Feed two host gamepads independently into ports 1 and 2, with keyboard
  unioned into port 1, SDL_GameControllerDB loading, hotplug, and persisted
  port assignment.
- Keep all host-to-core and core-to-host state crossing lock-free, bounded,
  arena/static-owned, and free of added input latency.
- Keep the headless CLI, benchmark, and test runners free of SDL gamepad code.

**Non-Goals:**

- DualShock 2 analog face buttons and PS2-specific commands (`40h`, `41h`,
  `4Fh` beyond zero replies), multi-tap, or non-pad controllers.
- Config-mode watchdog timing, analog LED hardware, actuator current limiting
  (libpad already enforces that in guest software), and force-feedback curves
  beyond mapping the two motor values.
- Controller remapping UI, bundling/downloading mapping files, or gamepad
  support in headless builds.

## Decisions

### 1. Core pad model and protocol live in `pad.h` / `sio0`

`pad.h` gains plain value types and per-port callbacks; SDL never appears in
the core:

```c
struct PadState {
  u16 buttons;           // active low
  u8 right_x, right_y;   // 00h left/up, 80h center, FFh right/down
  u8 left_x, left_y;
  u32 analog_generation; // incremented by the host per Analog-button request
};
struct PadOutput {
  u8 large;              // 00h..FFh large/left motor
  bool small;            // small/right motor on/off
  bool analog;           // current pad mode for host UI / stick fallback
  bool mode_locked;      // software lock from command 44h
};
using PadInputFn = PadState (*)(void* ctx, u32 port);
using PadOutputFn = void (*)(void* ctx, u32 port, PadOutput output);
```

`Pad` remains embedded in `Sio0Port` (allocation-free, survives machine reset
as inserted hardware). It stores the latched `PadState`, protocol phase/state,
current mode (`Digital`/`Analog`), configuration-mode flag, lock byte,
six-byte actuator map, `seen_analog_generation` plus a validity flag, and last
`PadOutput`. `Sio0` stores one input callback/context and one output
callback/context, both taking the port index; `MachineConfig` and `LaunchHost`
carry the same pair. The benchmark's scripted input adapter returns neutral
axes and its scripted buttons only for the port it scripts.

Protocol state machine:

- Address `01h` starts a packet, latches one `PadState` for the addressed port
  (the only host sample for that poll), and checks for a new Analog generation.
  The first sample after reset records the generation without toggling; later
  changes toggle digital/analog once when unlocked and not in config mode, and
  are consumed even when ignored.
- Reply IDs: `41h` digital, `73h` analog, `F3h` in configuration mode, followed
  by `5Ah` where the normal read/config formats specify it. Normal `42h`
  replies in digital mode are ID, `5Ah`, buttons lo/hi; in analog mode they
  append right X/Y then left X/Y (9 reply bytes total). Configuration-mode
  `42h` always includes the analog bytes. The existing per-byte exchange and
  `SIO0_TRANSFER_CYCLES` ACK window are unchanged; only the per-pad state
  advances across more bytes.
- Configuration commands follow the documented CTP2.0 subset: `43h` enter/exit
  (`F3h 5Ah` identity while inside), `44h` SetMainMode (mode 0/1, lock 3+),
  `45h` QueryModel (PSX analog type, 2 modes, 2 actuators, 1 combination),
  `46h` QueryAct (small on/off motor then large one-byte motor), `47h`/`4Bh`
  QueryComb, `4Ch` QueryMode (`0004h` digital, `0007h` analog), `4Dh`
  SetActAlign (store and echo previous six bytes), and `48h` as documented.
  DS2-only commands return zero-filled configuration replies so software sees
  a PS1 pad. All state is static data in `Pad`; no per-command allocation.
- Rumble is derived only from the MOT bytes accepted during a read command.
  With the default all-`FFh` actuator map the documented legacy single-motor
  pattern (`xx` in `40h..7Fh`, `yy` bit 0 set) turns the small motor on. After
  `4Dh`, actuator `00h` (small) and `01h` (large) map to the configured reply
  bytes: small is on/off from bit 0, large is the byte value. `PadOutput` is
  published through the callback whenever the decoded motors or visible mode
  change; reset clears config/map/motors and returns digital mode.
- `launch.cpp` sets `MachineConfig::pad_present = {true, true}` for frontend
  sessions. The bare `MachineConfig` default stays configurable so an empty
  port remains testable and a port still returns `FFh`/no ACK when absent.

The documented config-mode watchdog is not emulated. This is deliberate
high-level emulation; if a title relies on the watchdog to recover a stuck
config mode, it can be added later without changing the host boundary.

### 2. Host gamepad slots and SDL lifecycle in `frontend_sdl.cpp`

The frontend owns a fixed two-port controller table in its arena:

```text
Frontend
  +-- PadSnapshot input[2]    (main -> worker: seqlock + PadState)
  +-- PadFeedback feedback[2] (worker -> main: seqlock + PadOutput)
  +-- GamepadSlot device[2]   (main thread: SDL_Gamepad*, SDL_JoystickID,
  |                            name, stable identity, assigned port)
  +-- mapping file path       (arena string)
```

SDL gamepads are non-arena resources owned by the frontend: `SDL_OpenGamepad`
on `SDL_EVENT_GAMEPAD_ADDED` or startup enumeration, `SDL_CloseGamepad` on
`SDL_EVENT_GAMEPAD_REMOVED` and `frontend_destroy`. Device names/identities are
copied into the frontend arena when a device is opened. `SDL_INIT_VIDEO |
SDL_INIT_AUDIO` remains the required initialization; `SDL_INIT_GAMEPAD` is
initialized as an optional subsystem after it. If the subsystem or user
mapping file is unavailable, the window logs a warning and continues
keyboard-only, so a missing gamepad stack never prevents the application from
starting.

At startup, before opening any gamepad, the frontend builds
`<executable dir>/gamecontrollerdb.txt`, checks whether it exists, and calls
`SDL_AddGamepadMappingsFromFile`. A missing file is silent; a file that exists
but fails to load logs a warning and SDL's compiled-in mappings remain. The
path is built with SDL/base path APIs and arena strings; no new build artifact
or network fetch is required.

Controller-to-port assignment:

- Two ports, at most one gamepad per port. On connection, a gamepad matching a
  saved per-port identity is assigned there if free; otherwise it takes the
  first free port. Extra connected gamepads stay in an unassigned list.
- Selecting a controller already assigned to the other port swaps the two
  assignments; selecting `None` frees the port. Assignment changes take effect
  immediately on the main thread; port tables are main-thread-owned.
- Disconnecting stops rumble, closes the handle, frees the slot, and publishes
  a neutral `PadState` (`PAD_BUTTONS_RELEASED`, all axes `80h`) for that port.
- Saved identities are stable strings derived from the SDL device GUID and
  serial when available (`GUID` or `GUID:serial`, restricted to characters that
  are safe in the INI file). Identical controllers with no serial collide and
  match in enumeration order; the player can still swap them in the UI.

### 3. Sampling, mapping, and latency

`frontend_wait` drains SDL events and immediately samples both ports from the
current keyboard and SDL gamepad state (button/axis queries after the pump, not
an event backlog). Sampling happens every pump, including timeouts, and is
published before `frontend_wait` returns. Gamepad button/axis events are normal
SDL events, so `SDL_WaitEventTimeout` wakes on them just like key events; the
100 ms timeout is never part of the press-to-poll path. Nothing waits for
`frontend_present`, vsync, or a newly published game frame. No event queue,
input history, or per-frame latch is added: if several changes occur between
polls, the newest state wins.

The snapshot is a single-writer/single-reader seqlock per port: the main thread
writes the `PadState` payload, then publishes the sequence with release
ordering; the worker reads the sequence, copies the payload, and rechecks the
sequence, retrying on a write collision. This keeps all fields from one sample
consistent without a mutex on the controller-poll path.

Mapping rules (all in the frontend, from SDL positional enums):

- Face buttons: South -> Cross, East -> Circle, West -> Square, North ->
  Triangle. Back -> Select, Start -> Start, left/right shoulder -> L1/R1,
  left/right trigger axis at or above half travel -> L2/R2, D-pad -> direction
  switches, left/right stick click -> L3/R3.
- Sticks: SDL axis `-32768..32767` maps with a radial deadzone (about 12% of
  full travel) and magnitude rescaling to unit circle, then to PS1
  `00h..FFh` with center `80h`; negative X/Y are left/up (`00h`) and positive
  are right/down (`FFh`). The left stick feeds left X/Y; the right stick feeds
  right X/Y. Clamping to `00h..FFh` matches the documented square ADC field
  while the deadzone/rescale keeps small motion off the center byte.
- Digital-mode stick fallback: the frontend reads the port's latest feedback
  `analog` flag. While the emulated pad is digital, left-stick deflection past
  the deadzone sets the corresponding D-pad direction bits in the published
  state; while analog it leaves D-pad bits strictly to the D-pad. Mode feedback
  is one main-loop iteration behind a guest mode change, which only affects
  this host convenience and never the guest protocol.
- Keyboard keys continue to drive port 1 and are combined with the gamepad
  buttons by active-low AND. The ImGui keyboard-capture guard still suppresses
  only the keyboard contribution; gamepad state is not suppressed by shell
  keyboard focus.

Analog requests and UI feedback use the same locked-crossing pattern in the
opposite direction: clicking a port's Analog control increments
`PadState.analog_generation` on the main thread; the worker consumes it at the
next controller poll and writes the resulting `PadOutput` (mode and lock) into
the port feedback. The UI reads feedback for the displayed mode/lock state. A
guest command `44h` updates the same feedback. If the worker is not running,
the UI has no live pad and requests are ignored; the next boot resets the pad
to digital.

Rumble flow: the worker's `PadOutputFn` publishes `PadOutput` atomically into
the port feedback. On the main thread, `frontend_wait` reads feedback and, when
rumble is enabled and the motor values are non-zero, calls `SDL_RumbleGamepad`
with a short bounded duration (for example 200 ms) and re-arms it every pump so
the motor stays on while the guest holds it. Large motor `00h..FFh` scales to
the low-frequency channel `0..65535`; small motor `0/1` maps to high-frequency
`0/0xFFFF`. Zero values, pause, return to launcher, session stop, gamepad
unplug, disconnecting a slot, application shutdown, and the Rumble setting
being turned off all call the zero-strength stop path explicitly.

### 4. Settings and UI

`Options` adds `Str controller[2]` (saved identity per port, empty = automatic),
and `bool rumble_enabled = true`. `slopstation.ini` gets a `[controllers]`
section with `port1`, `port2`, and `rumble`; identity strings are validated by
their restricted grammar so a damaged value produces the existing parse
warning and automatic fallback. The launcher and running shell share the
existing settings path (and the CLI still ignores the file).

`Settings > Controllers` is a small main-thread view: two port rows (port
number, assigned device name or `None`, Analog control showing the live mode
and lock), a list/combo of connected unassigned/assigned controllers for
assignment/swap, and a Rumble checkbox. `UiModel` carries arena-owned view data
for the connected devices and port status; `UiCommand` carries port assignment
requests, per-port Analog requests, and the normal `settings_changed` flag.
`main.cpp` forwards assignment/Analog/rumble changes to the frontend live and
marks settings dirty; no machine restart is required. The frontend exposes
plain SDL-free queries/setters in `frontend_sdl.h` for the shell to list
devices, assign a device to a port, request Analog, and read port status.

### 5. Validation and schema maintenance

`tools/benchmark.cpp` adapts to the per-port `PadInputFn`. The generated
`src/platform/debug_state_schema.inc` is regenerated with the existing schema
tool so the new `Pad` fields (latched state, mode, config, lock, actuators,
rumble, generation) are visible to `slopstation_dbg` and the debug-state tests.
No hardware unit tests are added per project rules; SIO0 protocol changes are
validated with the BIOS boot path, a controller-using game, and the existing
test-ROM/build suites (`slopstation_test`, PeterLemon CPU, build with
`-DSLOPSTATION_BUILD_SDL=OFF` to keep core/launch/benchmark compiling without
SDL). Manual validation covers two gamepads, hotplug, a
`gamecontrollerdb.txt` override, analog-mode toggle, and rumble.

## Risks / Trade-offs

- **Added input latency** -> sampling and publishing stay in `frontend_wait`
  on the current controller state; gamepad events wake the wait; no queue or
  frame/present dependency is introduced. The seqlock reader retries only on
  an in-progress write and never blocks the worker behind presentation.
- **Gamepad subsystem absence or bad mapping file breaks startup** ->
  `SDL_INIT_GAMEPAD` and the mapping file are optional; failures log a warning
  and leave keyboard play and SDL built-in mappings working.
- **Protocol mismatch with libpad/games** -> implement the exact documented
  command lengths, IDs, mode table, actuator data, and repeated-query stability;
  exercise with BIOS and a controller-heavy game. Config watchdog is omitted;
  if a title relies on it, add idle-timer reset later without changing the
  host boundary.
- **Rumble stuck on** -> bounded SDL duration refreshed only while non-zero,
  plus explicit zero-strength stops on every lifecycle/unplug/disable path.
- **Angular/analog diagonal feel** -> radial deadzone and unit-circle rescale
  match the documented circular stick range; threshold values are design
  choices, not hardware claims.
- **Ambiguous duplicate controllers** -> stable GUID/serial identity, fallback
  to enumeration-order auto-assignment, and manual swap in the UI.

## Migration Plan

No data migration: existing `slopstation.ini` files gain optional keys with
defaults (automatic assignment, rumble enabled). Existing keyboard input is
unchanged. Reverting the change removes the `[controllers]` keys on the next
save and restores the digital-only core path. The benchmark and generated
debug schema must be updated in the same change as the callback/struct changes.
