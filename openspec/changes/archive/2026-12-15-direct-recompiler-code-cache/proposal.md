# Proposal

## Why

Compiling a block on first entry exposed the cost of the current recompiler
pipeline: every block creates a fresh asmjit `CodeHolder`/`Assembler`, a guest
flush that changes one block discards every compiled span, and a chained
successor that is not compiled yet returns to the scheduled runner before it
can be compiled and entered. The result is hundreds of extra block compiles
and full recompiles on code-generation changes compared with a direct
block-cache recompiler.

This change starts moving the backend to a direct, lazily-resolved code cache:
reuse compiler state, invalidate only blocks whose words changed, and let the
chain resolver compile an eligible successor on demand.

## What Changes

- Reuse the asmjit assembler state across block compilations in a thread-local
  scratch compiler instead of initializing a fresh `CodeHolder` and
  `Assembler` for every block.
- On a guest code-generation change, retire only compiled blocks whose
  instruction words no longer match the bus contents. Unchanged blocks keep
  their compiled code and patched fastmem callsites. A mapping change still
  discards every compiled block because direct accesses were built under the
  old mapping.
- Let the JIT chain resolver compile an eligible uncompiled successor and
  enter its chain entry directly, without returning to the scheduled runner.
  The generated block-end path and resolver check pending interrupts first so
  an interrupt is taken before the successor executes.
- Update the JIT execution specs to describe compile-on-first-entry, selective
  code-generation invalidation, and on-demand successor resolution.

## Out of Scope

- Replacing asmjit with a hand-written x64 emitter.
- Emitting host code directly from guest instruction words without the cached
  block IR.
- Guest-PC-keyed LUT invalidation by write range or dirty-page tracking.

## Risks / Trade-offs

- Reusing one thread-local compiler state assumes compilations on a thread are
  not reentrant; block compilation never triggers compilation recursively.
- Per-block invalidation must retire spans safely without clearing sites or
  patches belonging to unchanged spans; the next run-entry reclaim compacts
  retired spans and sites.
- Compiling inside the chain resolver must preserve observation-PC, interrupt,
  mapping, and low-RAM revalidation rules.
