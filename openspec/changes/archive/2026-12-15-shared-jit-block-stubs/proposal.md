# Proposal

## Why

Each compiled block still emits its own save/restore prologue, return epilogue,
deadline/interrupt checks, predicted-successor validation, and C chain-resolver
call. These sequences are identical for every block. Because compile-on-first-
entry pays compile cost for cold one-shot blocks, emitting the same dispatch
scaffolding hundreds of times dominates block compilation and grows generated
code.

The block body, shared prologue, shared return epilogue, and shared chain
resolver can be separated: a block emits a small root trampoline into the
shared prologue and keeps only guest-instruction code plus its slow-access
stubs, while all blocks share one return path and one chain resolver.

## What Changes

- Emit one shared JIT stub area per process containing the root prologue,
  return epilogue, and chain resolver.
- Compile each block root entry as a trampoline that saves the caller's `r14`,
  installs the block pointer, and jumps to the shared prologue. The shared
  prologue loads the guest memory base from the bus at run entry, sets up the
  pinned registers and frame, and jumps to the block body stored in
  `CachedBlock::jit_body_entry`.
- Replace per-block return epilogues with a jump to the shared return epilogue.
  The shared return restores the caller's `r14` from the trampoline's saved
  slot and returns the consumed cycle delta.
- Replace per-block chain dispatch sequences with a jump to the shared chain
  resolver, which keeps the existing deadline, pending-interrupt, predicted-
  successor, mapping, and C resolver checks.
- Keep per-block slow-memory stubs and fault-handler patch slots unchanged.

## Out of Scope

- Replacing asmjit with a hand-written x64 encoder.
- Emitting guest instructions directly without the cached block IR.
- Changing block semantics, fastmem patch recovery, or invalidation rules.

## Risks / Trade-offs

- Shared stubs are process-lifetime code adjacent to the singleton JIT runtime;
  they are allocated once and not tied to a machine arena.
- Stack frame layout must preserve Windows and System V register preservation
  and alignment: the per-block trampoline saves caller `r14` before the shared
  prologue saves the remaining callee-saved registers.
- The shared prologue loads `bus->fastmem_base` or `bus->ram` at run entry
  instead of baking a compile-time pointer; mapping invalidation rules remain
  unchanged.
