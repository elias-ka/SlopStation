# Design

## Context

See `proposal.md` - Why. The block emitter previously used asmjit's
`CodeHolder`/`x86::Assembler`, `finalize()`, `flatten()`,
`relocate_to_base()`, and `copy_flattened_data()`. The block builder also
persisted decoded `CachedOp` arrays for the interpreter and the JIT consumed
those arrays directly. The remaining conversion removes both dependencies from
the host-code emission hot path while retaining the interpreter and
differential oracle.

## Decisions

### D1 - Direct x86-64 encoder

`JitEncoder` in `src/emulator/jit_encoder.h` owns a flat reusable 32 KiB byte
buffer, assertion of capacity, and fixed-size label/fixup tables. It consumes
the existing asmjit register/memory/immediate operand objects for concise
call-site syntax but emits bytes itself:

- All label control transfers use rel32 displacements; forward fixups are
  patched during `finalize()`, and unresolved/capacity failures return false.
- Memory encoding handles optional base/index, REX B/X bits, SIB bytes for
  index or `rsp`/`r12` base, and disp8/disp32/absolute forms.
- Supported operations are exactly the JIT's forms: moves and extensions,
  ALU/test/cmp, shifts, `lea`, `bsr`, `not`/`dec`, push/pop, prologue calls,
  `setcc`/`cmovcc`, conditional/unconditional jumps, and `ret`.
- The encoder is a thread-local persistent scratch object reset per block.
  `jit_compile` encodes each block, finalizes fixups, allocates the exact span
  once, and copies bytes through the allocator's writable alias. Shared stubs
  use a local encoder once at startup.

asmjit remains linked for its operand vocabulary and dual-mapped
`JitRuntime`/`JitAllocator`; it is no longer used for instruction encoding or
CodeHolder relocation.

### D2 - Compiler-local guest-word decode

`code_cache_decode_jit_ops(Bus*, CachedBlock const*, CachedOp*)` decodes
`block->words[]` with the shared `decode_cached_op` decoder into a
compiler-local `CachedOp[BLOCK_MAX_OPS]`. It reconstructs the same delay-slot
flag from `slot_index`, trace side-exit flags from the trace flag/words/branch
shape, and load-delay specialization (`DELAYED`/`CANCELLED`/`IMMEDIATE`) from
successor reads/writes as the block builder.

`jit_compile` allocates this op buffer on the compiler stack and passes it to
`emit_block` alongside the original `CachedBlock*` (the original block pointer
must still be embedded in generated code for shared metadata/prediction
access). The emitter reads only the compiler-local ops; the persistent
`CachedBlock::ops` array remains for the block interpreter and tests.

### D3 - Behavioral invariants

The emitted ABI, shared stub layout, fastmem patch slot layout, callsite
metadata, slow-memory stub behavior, and invalidation generations are
unchanged. Encoder capacity/failure returns null from `jit_compile` and leaves
the block on the interpreter path (`JitState::Rejected` via the runner). All
architectural comparisons remain against `cpu_run_block`/`cpu_step` in the
existing differential and ROM suites.

## Risks / Trade-offs

- [Encoder bug in a rarely exercised instruction form] -> Supported forms are
  limited to those emitted by `jit_x64.cpp`; unsupported sizes/forms fail
  explicitly, and all CPU/JIT suites run in the default configuration.
- [Fixup capacity for very large blocks] -> blocks are capped at 24 ops and the
  fixup table is sized well above the per-block label count; overflow fails
  safely.
- [Compile cost of re-decoding words] -> the decode pass is cheap relative to
  emission and required to keep the JIT independent of persistent op IR.
- [Original block pointer identity] -> `emit_block` receives both the original
  `CachedBlock*` for emitted metadata and compiler-local ops, avoiding dangling
  stack pointers in generated code.
