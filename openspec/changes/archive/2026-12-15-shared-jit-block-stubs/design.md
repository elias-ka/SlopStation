# Design

## Context

See `proposal.md` - Why. The JIT currently emits a full pin/register prologue,
epilogue, and chain-resolution tail into every compiled span. With compile-on-
first-entry this per-block scaffolding is emitted at a high rate. The block
body and per-access slow stubs remain per block; the shared parts can live in a
single process-wide stub region, just like the fault handler and chain resolver
already operate on the active root frame.

## Decisions

### D1 - One process-wide shared stub region

`jit_shared_stubs()` lazily emits three labels into one frame allocated from
the singleton `JitRuntime` allocator:

1. `root_entry`: the existing prologue for the host ABI. On Windows it maps
   `rcx/rdx/r8/r9` into `rbx/rbp/r15/r13`, saves the register set, allocates
   `JIT_FRAME_SIZE`, loads `JIT_CYCLES_REG`, and records the start cycles. On
   System V it maps `rdi/rsi/rdx/rcx` into `rbx/rbp/stack/r15/r13`, saves the
   register set, and records the start cycles. It then loads `r12` from
   `Bus::fastmem_base` or falls back to `Bus::ram`, and jumps through
   `CachedBlock::jit_body_entry`.
2. `return_entry`: zeroes `in_delay_slot`, publishes `cycles_total`, computes
   the returned cycle delta, restores the stack frame and saved registers
   (including the caller `r14` saved by the root trampoline), and returns.
3. `chain_entry`: the existing deadline, pending-interrupt, `no_chain`, map-
   generation, predicted-successor, and C resolver checks. Failure jumps to
   `return_entry`; success jumps to the resolved chain entry.

The stub region is process-lifetime because it is safe to share across all
machines and requires no per-machine state; it is never released by a machine
destroy.

### D2 - Per-block root trampoline and body entry

`emit_block` starts each block with:

```text
push r14
mov r14, imm64(block)
mov rax, imm64(shared.root_entry)
jmp rax
```

The trampoline saves the caller's `r14` before replacing it with the block
pointer, then enters the shared prologue. The shared prologue does not push
`r14` again; the shared return restores the caller's value by popping the
trampoline slot after the root-saved registers. The total pushed bytes and frame
size remain identical to the old per-block prologue, preserving Windows and
System V stack alignment and ABI restoration.

The block body remains at the old `chain_entry` offset; `jit_compile` publishes
that address in `CachedBlock::jit_body_entry` for both normal and low-RAM
blocks. The shared prologue jumps through `jit_body_entry`; chain dispatch
still targets `jit_chain_entry`, which remains null for low-RAM blocks so they
must revalidate through the root entry.

### D3 - Shared return and chain tail

All per-block `return_block` jump targets land at a two-instruction tail that
loads `shared.return_entry` and jumps to it; all non-`BLOCK_FLAG_WRITES_SR`
block ends load `shared.chain_entry` and jump to it. This removes the old
per-block epilogue and the old per-block inline chain-resolver sequence.
Per-block slow-memory stubs still use the local `return_block` label and thus
reach the shared return path with the same architectural state.

## Risks / Trade-offs

- [Shared stub allocation failure] -> `jit_compile` fails cleanly before
  emitting a block and the interpreter fallback runs.
- [Registers clobbered by shared root] -> Only caller-saved scratch registers
  are used before the frame is installed; `r14` is saved by the trampoline and
  all callee-saved registers are restored by the shared return.
- [Compiler/assembler architecture mismatch] -> Shared stubs are emitted with
  the same `JitRuntime` environment and host-conditional register mapping as
  block code.
- [Root entry ABI changes for tests] -> Root entry remains a standard
  `(Cpu*, Bus*, CodeCache*, u64) -> u32` host function pointer; the trampoline
  calls the shared prologue internally.
