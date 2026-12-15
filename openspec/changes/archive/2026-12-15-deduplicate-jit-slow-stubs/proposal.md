# Proposal

## Why

Each dynamic fastmem memory operation currently emits its checked slow path
twice: one copy inline for the alignment check and a second out-of-line copy
for the fault handler's patched jump slot. The two copies have identical
semantics and register-cache snapshots, so compiling every memory operation
emits duplicate code and contributes to compile-on-first-entry cost.

One out-of-line slow stub per dynamic fastmem access can serve both the
alignment branch and the fault handler's patched jump slot. The fast path then
falls straight through to the next operation (or load commit) without a local
jump around inline slow code.

## What Changes

- Emit a single out-of-line slow-memory stub per dynamic fastmem access.
- Point both the width-alignment failure branch and the fault handler patch
  slot at that stub.
- Snapshot the pre-access register cache before load commit so the slow stub
  spills the same register state as before.
- Simplify the load data-cost branch to fall through to the commit point after
  the RAM/BIOS cost update.
- Keep inline checked slow paths for no-window fallback, static non-fastmem
  addresses, and `slow_pc`/missing-handler blocks.

## Out of Scope

- Changing fastmem patch recovery, alignment exceptions, cycle costs, or
  register-cache semantics.
- Replacing asmjit or changing block invalidation rules.

## Risks / Trade-offs

- [Alignment branch and fault patch sharing a label] -> Both paths jump to the
  same out-of-line stub with the pre-access cache snapshot and do not execute
  any partial direct access.
- [Register-cache snapshot timing] -> Snapshot before post-load commit and
  after only read-only operand preparation, so the slow path spills the same
  register state as the old inline stub.
- [Load fast-path layout] -> The RAM/BIOS cost branch falls through to commit;
  both paths charge the same fetch/data costs as before.
