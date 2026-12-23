# Design

## Context

See `proposal.md`. `frontend_wait` drains SDL events, then publishes both
ports from current keyboard state and SDL gamepad state. `frontend_present`
can block on vsync for about one refresh, so key-down and key-up events can be
drained together while `SDL_GetKeyboardState` already reports released. The
worker polls the pad through SIO0 at the guest's poll rate (about once per
field in Crash Bandicoot).

## Goals / Non-Goals

**Goals:**

- Preserve a mapped keyboard tap that begins and ends between published
  snapshots.
- Keep the snapshot lock-free, bounded, and allocation-free.
- Keep held-key release immediate once the minimum press window has elapsed.
- Suppress retained presses while the shell owns the keyboard and across session
  stop/reset.

**Non-Goals:**

- Buffering or replaying key presses in order beyond the minimum press window.
- Latching or repeating gamepad input; gamepad changes still collapse to the
  newest sampled state.
- Changing SIO0 controller protocol, timing, or emulator-side polling.

## Decisions

- Add a fixed `u64 keyboard_latch_until[KEYBOARD_BUTTON_COUNT]` to `Frontend`,
  allocated as part of the arena-owned frontend value. `KEYBOARD_BUTTON_COUNT`
  comes from the static keyboard scancode-to-pad-button table shared by event
  latching and snapshot sampling. Zero means no retained edge.
- On a non-repeat `SDL_EVENT_KEY_DOWN` for a mapped scancode, record
  `SDL_GetTicksNS() + FRONTEND_KEY_LATCH_NS` unless ImGui currently captures the
  keyboard. The interval is 50 ms, about three NTSC fields, so an
  at-field-rate controller poll is guaranteed to sample the retained press
  while the edge still expires if the guest stops polling.
- `frontend_keyboard_buttons` clears expired deadlines and unions held keys
  with unexpired deadlines, producing the same active-low button mask. A held
  key older than the latch window relies only on held state, so its release is
  immediate on the next sample.
- Clear all deadlines when ImGui captures the keyboard, when
  `frontend_reset_pad_feedback` runs, and when `frontend_stop_worker` joins the
  session (pause, reset, return to launcher, or shutdown). No press can leak
  into a menu or a later session.

## Risks / Trade-offs

- A quick tap is reported pressed for up to 50 ms instead of its physical
  duration. This is shorter than a typical held press, does not create repeat
  presses, and still releases before the next game action for most games.
- A press that occurs while the guest is not polling at all (loading) can
  expire before the next poll. That is intentional: stale inputs should not
  fire later.

## Migration Plan

No persistence or API changes. Rollback removes the latch array and table loop,
restoring the direct keyboard-scan checks.

## Open Questions

None.
