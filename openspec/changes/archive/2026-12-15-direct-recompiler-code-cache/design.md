# Design

## Context

See `proposal.md` - Why. The backend currently builds one `asmjit::CodeHolder`
and `x86::Assembler` per compiled block, runs a global scan on code-generation
changes and discards all spans when any block word changed, and leaves
uncompiled chain successors to the scheduled runner. The block cache and
interpreter remain the semantic oracle, so the conversion changes the recompiler
lifecycle without removing the interpreter fallback.

## Goals / Non-Goals

**Goals:**

- Remove per-block asmjit holder initialization/allocation overhead by reusing
  assembler state on each host thread.
- Invalidate only compiled blocks whose words changed on non-mapping
  code-generation changes; preserve unchanged compiled code and fastmem patch
  state.
- Let the JIT chain resolver compile an eligible successor on demand and enter
  it directly, while preserving observation, interrupt, mapping, low-RAM, and
  device boundaries.
- Bring `jit-execution` specs in line with compile-on-first-entry and
  selective invalidation.

**Non-Goals:**

- Hand-written x64 encoder replacement or direct guest-word emission; those
  remain follow-up conversion steps.
- Page-keyed LUT or write-range invalidation.
- Removing the block interpreter or its IR.

## Decisions

### D1 - Reuse one assembler scratch per host thread

`jit_compile` will use a thread-local scratch object holding an
`asmjit::CodeHolder` and `x86::Assembler`, initialized once with the
`JitRuntime` environment/features and attached once. Each compilation calls
`CodeHolder::reinit()` to reset sections, labels, and emitted bytes while
retaining the underlying buffers, then emits, finalizes, flattens, relocates,
and copies into the dual-mapped `JitAllocator` span as before. On any
finalize/relocate/copy failure the scratch is left reusable because the next
`reinit()` resets state. Compilation is not reentrant on a thread; a
machine's compile path never invokes another compilation.

Rejected: keeping a `CodeHolder` in the arena per machine. asmjit owns
internal allocations and buffer lifetimes; a reusable scratch matches asmjit's
documented `reinit()` strategy and avoids adding a host allocator to the
arena-backed struct.

### D2 - Selective code-generation invalidation

When `bus->code_generation` changes without a mapping change:

1. Scan compiled blocks as today, comparing each block's words with the bus.
2. For a block whose words still match and whose mapping still matches, keep
   `jit_entry`, `jit_chain_entry`, `jit_span_rx`, `jit_state`, and its fastmem
   patch sites untouched.
3. For a block whose words no longer match, call the backend's `retire` on its
   span, clear its JIT entry, chain entry, span pointer, prediction fields,
   `jit_state`, and `hot` counter. Leave its cached IR words so the next lookup
   detects the mismatch and rebuilds the block. Do not call the global backend
   flush, so unchanged spans and their callsites survive; `reclaim` at run
   entry releases retired spans and compacts sites.
4. When the mapping generation changed, keep the existing full discard path:
   clear every block's JIT fields, flush all spans, and clear slow-PC marks.

The pure-flush contract already allows blocks whose words did not change to be
reused; this decision extends that from "reuse the block and recompile every
compiled span" to "keep each unchanged compiled block and its patches". A
changed target's `jit_chain_entry` becomes null, so generated chain code fails
its entry test and goes through the resolver; the resolver can compile/enter
or return to the runner.

### D3 - Resolver compiles eligible successors on demand

`cpu_jit_chain` gains the cache's first-entry compile path:

- Before resolving a successor, refuse if `cpu->irq_pending != 0` (the runner
  must take the interrupt at block entry) in addition to the existing
  exception/immediate/delay-slot/non-cacheable checks.
- The generated block-end path checks `Cpu::irq_pending` before the inline
  predicted-successor fast path and returns to the runner when set, so an
  interrupt cannot be skipped by chaining.
- After `code_cache_lookup`, if the block is in `JitState::None` and
  `bus_fetch_is_cacheable`, compile it through the same helper the runner uses
  (respecting the existing hot-threshold bookkeeping). If compilation succeeds
  and the block has a chain entry, publish the prediction and return it. Low
  RAM blocks compile their root entry but still return null here because their
  chain entry is suppressed, so the runner revalidates them before entry.
- If compilation fails or the block is ineligible, return null so the runner
  handles the block/interpreter path.

### D4 - Spec alignment

The `emulator/jit-execution` delta updates the existing hot-threshold and
resolver scenarios to compile-on-first-entry, adds the selective invalidation
scenario, and records that the chain resolver compiles eligible uncompiled
successors and that pending interrupts return to the runner.

## Risks / Trade-offs

- [Thread-local scratch retained per worker thread] -> bounded by host thread
  count; compilation is only on emulation threads that use the JIT.
- [Retired span sites still occupy the site table until reclaim] -> reclaim
  runs at every `cpu_run_until` entry after invalidation and during eviction
  paths as today; compilation checks site capacity and fails safely.
- [Resolver compilation skips the runner's IRQ check] -> generated chain code
  checks `irq_pending` before chaining and the resolver refuses when pending, so
  the runner takes the interrupt.
- [Low-RAM blocks compiled from chain path] -> chain entry remains null for
  low-RAM blocks, so they return to the runner and revalidate words before root
  entry.
- [Benchmark noise] -> record fastmem-on/off and compile/patch counts; do not
  gate CI on timing.

## Migration Plan

1. Add reusable thread-local assembler scratch and verify differential/CPU
   suites.
2. Replace global flush for non-mapping code-generation changes with per-block
   retirement; add a test proving an unchanged block keeps its compiled entry
   and patched callsite while a changed block is retired.
3. Add on-demand successor compilation and pending-interrupt chain checks to the
   chain resolver; add tests for uncompiled successor resolution and interrupt
   boundary behavior.
4. Update and verify `jit-execution` specs; benchmark before/after.
5. Rollback: revert the change; the block interpreter remains the fallback and
   no guest state changes.
