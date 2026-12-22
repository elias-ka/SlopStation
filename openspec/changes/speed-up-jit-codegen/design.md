# Design

## Context

See `proposal.md` - Why. The JIT emits blocks through a direct x86-64 encoder
and chains through `CachedBlock::jit_next_pc` / `jit_next_block` in the shared
chain dispatch. `can_inline` is the allowlist for the fast emission path; other
ops call `cpu_jit_step_op`, which executes `step_cached_op` and flushes the
four-register guest cache. `emit_memory` already emits direct fastmem accesses
with a fault-patch slot for aligned `Lb/Lh/Lw/Lbu/Lhu/Sb/Sh/Sw/Lwc2/Swc2`.
`add/sub/addi` overflow is handled in C in `op_add`/`op_sub`/`op_addi` and
`Mul/Div` through `cpu_jit_muldiv`.

Low-RAM blocks are marked `BLOCK_FLAG_LOW_RAM`, excluded from predicted chain
targets, and revalidated with `memcmp(bus->ram + offset, block->words, ...)` on
every lookup. Every code-generation change iterates all `cache->block_count`
(16,384) slots looking for compiled blocks and calls `code_cache_words_match`.

## Goals / Non-Goals

**Goals:**

- Keep common MIPS operations and ordinary control flow in generated code, and
  keep returns/alternating indirect targets on the JIT chain fast path.
- Make code-generation invalidation cost proportional to compiled blocks, not
  the full cache table.
- Keep every architectural effect, cycle count, flag, exception, and delay-slot
  behavior identical to the interpreter and existing JIT differential tests.

**Non-Goals:**

- No change to block construction policy, watch PCs, trace mode, or the
  interpreter fallback contract.
- No removal of the checked/slow helper path; it remains the cold fallback for
  exceptions, faults, isolated mode, and rare edge cases.
- No rewrite of the asmjit dependency or the direct encoder foundation beyond
  adding the needed instruction forms.
- No low-RAM write tracking that adds an unconditional check to every RAM store
  in every path; the chosen tracking mechanism must be bounded and fall back.

## Decisions

### D1. Inline overflow arithmetic with cold exits

Emit `Add`/`Sub`/`Addi` as native 32-bit add/sub followed by a conditional
overflow branch to an out-of-line cold exit. The cold exit synchronizes
`JIT_CYCLES_REG` to `Cpu::cycles_total`, publishes `pc`/`next_pc`/delay flags,
and calls the existing op handler to take `EXC_OVF` with exact EPC and
branch-delay status. The hot path keeps the destination in the register cache
when live, matching `emit_cached_binary`/`emit_cached_immediate`; for register
zero the write is discarded. Immediate operands use the precomputed signed
`op->aux`.

### D2. Inline multiply and divide

Add a generated inline sequence for `Mult`/`Multu` using x86 `imul`/`mul`,
storing `eax`/`edx` into `Cpu::lo`/`Cpu::hi`. Compute `muldiv_ready` with the
documented magnitude thresholds (6/9/13 cycles for multiply, 36 for divide)
using the same signed-magnitude rules as `mul_latency` in `cpu.cpp`; generate a
compact compare/select sequence and verify it against the helper over all
threshold boundaries and negative operands. `Div`/`Divu` test denominator zero
and the signed `0x80000000 / -1` special case before using `idiv`/`div`, or
branch to the C helper for those rare edge cases; successful division writes
lo/hi and sets the fixed 36-cycle ready value. Preserve `Mfhi`/`Mflo` wait
behavior and `mthi`/`mtlo` clearing `muldiv_ready`.

### D3. Inline unaligned load/store and COP0 operations

For `Lwl`/`Lwr`/`Swl`/`Swr`, emit the aligned-word fastmem access (`addr & ~3`)
through the same fault-patch slot as other fastmem memory operations, then apply
the exact byte-merge formula using the address low bits and shift/mask
sequences. Loads feed the normal `BLOCK_LOAD_*` commit path, including load
delay and cancel modes; stores write the merged aligned word. Any fault,
misaligned/isolated case, or slow page uses the existing helper/slow stub and
does not end the block for a plain completed access once the slow-memory
continuation work is present; this change's fallback remains safe independently.

Inline `Cop0` `mfc0` (including PRID constant behavior) and `mtc0` writes that
do not end the block, preserving `PRID` read-only handling, CAUSE writable bits,
and `irq_pending` refresh where needed. Keep SR/CAUSE writes and RFE on the
existing block-end/cold path because they change interrupt/memory-mode state;
`mtc0`/`rfe` flags already mark `BLOCK_FLAG_WRITES_SR`. Inline emission must
still return to the scheduler after a write that changes execution mode.

### D4. Multi-way successor cache and return stack

Extend `CachedBlock` (or an adjacent arena-owned prediction table) with a
second successor link and a small shared return-address stack in `CodeCache`:

- `Jal`/`Jalr` push the predicted return PC; `Jr` can try a predicted return
  target before the generic successor check;
- chain dispatch validates PC, block count/liveness, `map_generation`, trace
  flag, and low-RAM eligibility exactly as today before jumping;
- the C `cpu_jit_chain` resolver fills both successor slots and the RAS on a
  miss; invalid targets clear the stale entry and fall back to the C resolver.

Prediction state is hint-only: it can only skip the C resolver, never skip
validation. Clearing on flush/map change is sufficient; stale entries fail the
existing PC/generation checks. Use arena-owned fields in `CodeCache`/CachedBlock
and keep the fixed struct-size assertions updated (recompute the exact size in
the implementation). A larger layout change is avoided; if the prediction
table grows beyond the block struct, place it in a parallel arena array indexed
by block slot.

### D5. Low-RAM chaining and adaptive write tracking

The existing per-lookup `memcmp` exists because CPU stores to the first 64 KiB
can patch code without a guest FlushCache. Use the guest window's read-only
protection on low-RAM views when available:

1. Protect low-RAM views read-only while low-RAM blocks are cached and no low
   RAM write has occurred; low-RAM blocks may then chain like normal RAM blocks
   because a write would fault before changing bytes.
2. On a low-RAM write fault, bump a `low_ram_generation`/code generation,
   invalidate affected blocks, unprotect the low-RAM views so the faulting
   access can complete, and mark low RAM dirty. While dirty, retain the current
   word-comparison revalidation and no-chain behavior for low-RAM blocks until
   the next code cache flush/reset/re-protection point.
3. If page protection is unavailable or a mapping/platform cannot support it,
   keep the existing revalidation path unchanged.

This makes stable kernel patches cheap without penalizing low RAM that is
actively used as writable data. It also keeps the low-RAM flag checks in the
generated chain path explicit and data-driven rather than implicit.

### D6. Compiled-block invalidation list

Add an arena-owned compact array of compiled block indices (plus position
bookkeeping or scan-on-unlink cost bounded by compiled count) in `CodeCache`.
Append when a block becomes `Compiled`, remove on eviction/rebuild/flush, and
iterate that list in `cpu_run_until` on generation changes instead of scanning
all `block_count` slots. Preserve selective word-match retention and span
retirement exactly. The list is sized at most `BLOCK_CACHE_BLOCKS`; removal can
use swap-remove with an index stored in `CachedBlock`.

### D7. Deferred block-end pc/delay publication

On the chain fast path, avoid writing the full architectural
`pc`/`next_pc`/`current_pc`/`delay` set at every block end when the next
chained block does not need C-visible state. Keep the validated next PC in the
generated frame/register and publish the architectural fields at:

- the shared return epilogue,
- any helper/slow/exception stub call,
- watch/side-exit/block-boundary exits that return to C.

Any op that uses `Cpu::pc`/`next_pc` in a helper must publish first. This is
the highest-risk sub-change; implement it last behind paired benchmarks and
full differential tests, and keep the old per-block publication path as a
compile/runtime fallback if it cannot be made invariant-clean.

## Risks / Trade-offs

- [Inline overflow or divide edge changes exception state] -> Cold exits reuse
  the existing interpreter handler path with all state synchronized; run
  PeterLemon CPU tests, JaCzekanski CPU JIT suite, and random differential
  cases around overflow/divide-zero/INT_MIN/-1.
- [Underlying host `idiv` traps on edge cases] -> Test operands before the
  instruction and branch to the C helper for zero/overflow; never let a guest
  operand trap the host process.
- [Successor/RAS prediction enters the wrong block] -> Every prediction checks
  pc, liveness, flags, and map generation; predictions are hints only and may
  not skip any current validation. Differential JIT runs cover alternate call
  sites and self-modifying map changes.
- [Low-RAM write protection faults/hot-fallback costs] -> Keep an unprotected
  dirty mode that uses the current revalidation path; verify both stable and
  actively-written low-RAM workloads.
- [Deferred pc publication breaks a cold op/helper] -> Gate it last, audit every
  generated call site and exception path, and differential-test watch/exception/
  delay-slot cases before enabling by default.
- [Compiled list/count mismatch] -> Keep list mutations paired with
  `jit_state` transitions and add an invariant/debug validation over
  compile/evict/flush cycles.

## Migration Plan

Land in measured, independent groups: (1) inline overflow arithmetic, (2)
inline multiply/divide and COP0, (3) unaligned memory ops, (4) successor/RAS
prediction, (5) compiled-block list and low-RAM tracking, (6) deferred block-end
publication only if profiling and tests support it. Each group has a paired
benchmark and rollback point.
