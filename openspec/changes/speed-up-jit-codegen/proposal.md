# Proposal

## Why

The ALU JIT reaches ~463M cycles/s on a tight integer loop, but real game code
frequently leaves the inline subset. `can_inline` excludes overflow-checked
`Add`/`Sub`/`Addi`, unaligned `Lwl`/`Lwr`/`Swl`/`Swr`, `Mult`/`Multu`/`Div`/
`Divu`, and `Cop0` instructions; each falls back to a C helper that flushes the
guest register cache and pays the full C ABI (`emit_inline` /
`emit_helper_call` in `src/emulator/jit_x64.cpp`). The JIT also predicts only one
successor per block, so a function returning to alternating call sites misses
the fast chain path and enters the C `cpu_jit_chain` resolver; low-RAM blocks
never chain and compare their words on every lookup; and every block end
serializes full architectural pc/delay state before the chain resolver
revalidates pc, block, and map generation. A guest `FlushCache` or COM_DELAY
change scans all 16,384 block slots and word-compares every compiled block.

These costs are paid in proportion to executed blocks/instructions and are not
visible in the pure straight-line ALU benchmark but are significant in game
code with calls, unaligned accesses, arithmetic, and kernel helpers.

## What Changes

- Inline `Add`, `Sub`, and `Addi` with native overflow detection and a cold
  exception exit that preserves exact EPC/current-pc/delay-slot/cycle state.
- Inline `Lwl`/`Lwr`/`Swl`/`Swr` in the fastmem path with exact aligned-word
  merge semantics and a checked fallback for faults/isolated/edge cases.
- Inline `Mult`/`Multu`/`Div`/`Divu` using x86 multiply/divide with exact
  PS1 HI/LO results, divide-by-zero/overflow edge behavior, and `muldiv_ready`
  latency, removing the C helper call and its register saves.
- Inline `Cop0` data moves/RFE where block semantics allow, preserving the
  existing block-end rules for SR/CAUSE changes and `irq_pending` refresh.
- Add a multi-way successor/return prediction cache so `Jal`/`Jalr`/`Jr`
  returns and alternating branch targets stay on the JIT chain fast path when
  their target and generation validate.
- Reduce low-RAM entry overhead by tracking low-RAM writes with an adaptive
  write-protect/tracking path and allowing low-RAM chain targets while writes
  cannot have stale code; fall back to the existing word-comparison
  revalidation when write tracking is unavailable or low RAM is actively
  written.
- Reduce per-block end state serialization on chained blocks and maintain a
  compiled-block list so code-generation invalidation visits only compiled
  blocks instead of all 16,384 slots.
- Add JIT differential, CPU conformance, and paired benchmark gates for each
  group.

Explicitly out of scope: guest-visible instruction semantics, timing, or
exception changes; the slow-memory continuation/mapping work owned by
`speed-up-jit-slow-memory`; scheduler/device changes; new JIT backends or
non-x86-64 targets; changing the block cache size or guest code coherency
contract.

Affected subsystem: x64 JIT and block execution (`src/emulator/jit_x64.cpp`,
`src/emulator/jit_encoder.h`, `src/emulator/block_cache.h`,
`src/emulator/block_cache.cpp`, `src/emulator/cpu.cpp`).

Hardware references: `ps1_docs/cpu/cpuspecifications.md` (overflow exceptions,
load delay, LWL/LWR/SWL/SWR, multiply/divide latency, COP0, delay slots),
`ps1_docs/kernelbios/file-execute-and-flush-cache.md` (cache flush contract and
low-RAM code patching), and `ps1_docs/system/memorymap.md`.

## Capabilities

### New Capabilities

- None. This is an internal JIT performance change with no guest-visible
  behavior change; `.openspec.yaml` sets `skip_specs: true`.

### Modified Capabilities

- None.

## Impact

- `src/emulator/jit_x64.cpp`: inline opcode emission, cold exception helpers,
  successor cache/return stack, block-end state handling, chain dispatch.
- `src/emulator/jit_encoder.h`: additional x86-64 encodings for inline ops,
  conditional moves, divide/multiply, and merge/shift sequences.
- `src/emulator/block_cache.h`, `src/emulator/block_cache.cpp`: successor cache
  fields/list bookkeeping, low-RAM tracking, compiled block list.
- `src/emulator/cpu.cpp`, `src/emulator/machine.cpp`: low-RAM write tracking
  and invalidation hooks.
- `src/tools/benchmark.cpp` / tests: JIT differential and performance cases.
