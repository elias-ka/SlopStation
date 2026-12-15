# Design

## Context

See `proposal.md` - Why. In `emit_memory`, the fastmem dynamic path currently
creates a local `slow` label and emits `emit_slow_memory` inline, then also
registers a `JitStub` whose `label` is a second new label emitted in the
out-of-line stub loop at the end of `emit_block`. The alignment check branches
to the inline copy while the fault handler patches the slot to the out-of-line
copy. Both copies carry the same cache snapshot and helper call.

## Decisions

### D1 - One label, one out-of-line emission

`emit_memory` creates one `slow` label for the dynamic fastmem access and
stores it in the new `JitStub::label` instead of creating a second label. The
local inline `emit_slow_memory` emission is removed. The alignment branch
emits `jnz(slow)` and the fault handler still patches the slot to
`stub_offset`, which is bound to the same label in the out-of-line stub loop.

Because the slow path now lives out of line, the fast store path falls directly
through to the next operation, and the fast load path falls through its
RAM/BIOS cost branch to the load-commit code. No jump around inline slow code
is needed.

### D2 - Pre-access cache snapshot

The `JitStub` cache snapshot is copied after the direct load/store instruction
bytes are emitted but before `emit_memory_load_commit` can update the live
register cache mapping. The slow stub restores that snapshot into
`emit->cache` before calling `emit_slow_memory`, so its `cache_flush` spills
the exact guest registers that were cached before the access.

### D3 - Unchanged fallback paths

The no-window software fast path keeps its process-local slow label and inline
checked helper path. Static zero-base non-direct addresses, `slow_pc` blocks,
and builds without a fault handler still call `emit_slow_memory` directly.
Only the window-backed, patchable dynamic path shares one out-of-line stub.

## Risks / Trade-offs

- [Code size of an out-of-line stub] -> The stub is still emitted once per
  access; only the duplicate inline copy is removed.
- [Label assigned to `JitStub` before binding] -> asmjit labels are opaque ids,
  and the stub loop binds the same id after the main block emission; the
  alignment branch and patch metadata both resolve through that id.
- [Load commit snapshot ordering] -> Snapshotting before commit is covered by
  existing load-delay/mode and fastmem differential tests.
