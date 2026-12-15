# Proposal

## Why

Block compilation still went through a heavier assembler lifecycle than
runtime code generation needs: a `CodeHolder`/`Assembler` pipeline finalized,
flattened, relocated, and copied each block, and the emitter consumed the
persistent decoded `CachedBlock::ops` IR built for the block interpreter. The
remaining conversion should make host code generation direct: emit the small
supported x86-64 instruction set straight into a reusable persistent byte
buffer, and decode the block's raw guest instruction words into a
compiler-local op buffer at compile time.

## What Changes

- Add a direct x86-64 encoder (`src/emulator/jit_encoder.h`) supporting the
  instruction/operand forms the JIT emits, with fixed-size local label/fixup
  handling and a reusable thread-local byte buffer.
- Emit both compiled blocks and the shared root/return/chain stubs through the
  direct encoder. Allocate the executable span only after finalization and copy
  the flattened bytes into it; remove the block `CodeHolder`/`finalize`/
  `flatten`/`relocate_to_base`/`copy_flattened_data` lifecycle. asmjit remains
  only as the operand/register vocabulary and the executable-memory allocator.
- Decode a block's raw instruction words into a compiler-local `CachedOp` buffer
  with `code_cache_decode_jit_ops` during `jit_compile` instead of reading the
  persistent decoded-op IR. Reconstruct delay-slot, side-exit, and load-mode
  metadata from the raw words and block shape.
- Keep the generated-code ABI, shared stub layout, fastmem patch slots, block
  semantics, and interpreter fallback unchanged.

## Risks / Trade-offs

- [Hand-written encodings can drift for rarely emitted forms] -> Only the
  instruction forms used by the JIT are implemented; each encoder method asserts
  or fails compilation for unsupported operands, and the existing CPU/JIT
  differential suites gate correctness.
- [Duplicate decode cost on first compile] -> Decoding is small compared with
  emitting host code, and compile-on-first-entry already occurs once per block
  per generation; the compiler-local ops are not retained.
- [Reusable fixed-size encoder buffer] -> Blocks exceeding the buffer or
  fixup/label limits fail compilation cleanly and fall back to the block
  interpreter.
- [Shared stubs still need executable allocation] -> Shared stubs use the same
  direct encoder once and remain process-lifetime code; only the singleton
  executable allocator comes from asmjit.
