# Proposal

## Why

Keyboard state is published only when the main thread drains events between
presentations. The main thread can be blocked inside `SDL_RenderPresent` for
about a refresh, so a quick tap (for example Crash Bandicoot's spin button) can
have both its key-down and key-up drained in one pass. `SDL_GetKeyboardState`
then reports the key released, no published snapshot ever contains the press,
and the guest controller poll never sees it.

## What Changes

- Record mapped keyboard key-down edges on the main thread and keep each edge
  pressed in the published port-1 snapshot for a bounded minimum interval,
  independent of whether the physical key is still held.
- Drive the keyboard mapping from one table shared by the event latch and the
  snapshot sampler.
- Drop retained edges while the shell captures the keyboard and when a session
  stops, pauses, or resets, so a tap is never replayed into a menu or a later
  session.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `platform/host-loop`: keyboard taps shorter than a snapshot interval are
  retained for a bounded interval so an at-field-rate controller poll observes
  them, without queuing repeats.

## Impact

- `src/app/frontend_sdl.cpp` (keyboard mapping table, key-down latch, snapshot
  sampling, session/capture cleanup)
- `openspec/specs/platform/host-loop/spec.md` (keyboard tap retention
  requirement)

The guest-facing SIO0 controller protocol and timing are unchanged and still
follow `ps1_docs/sio/controllersandmemorycards/controllers-standard-digital-analog-controllers.md`.
