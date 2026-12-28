# Proposal

## Why

Games and BIOS code spend many frames spinning in tight polling loops waiting
for GPU, DMA, CD-ROM, interrupt, or memory flags. The scheduled CPU runner
re-executes the same side-effect-free block every iteration until the next
device deadline, burning host time without making progress. The wait can be
skipped by detecting that an iteration leaves the architectural state unchanged
and fast-forwarding the remaining whole iterations up to the next scheduler
deadline.

## What Changes

- Mark cached blocks that are pure self-loop poll candidates at build time:
  only local ALU ops, aligned side-effect-free loads, and a taken branch back
  to the block's own PC, with no stores, calls, coprocessor/GTE/SR writes, or
  watch PCs.
- Classify pure reads (RAM/BIOS/scratchpad plus side-effect-free status
  registers: I_STAT/I_MASK, DMA registers, CD-ROM status/control, SPU status)
  so device reads with FIFO or ack side effects are never skipped. GPUSTAT is
  excluded because its scanline parity bit can change without a scheduled
  hblank deadline.
- Detect a fixed-point iteration at block entry/exit (same general registers,
  HI/LO, and pending loads) and advance the cycle total by whole loop
  iterations up to the CPU runner's deadline, preserving exact cycle totals
  and letting the scheduler service devices at their deadlines.
- Cover the interpreter block runner, the stats/prepared path, and the JIT
  path (a spin-candidate block returns to the prepared runner between
  iterations instead of chaining indefinitely).
- Add benchmark/test coverage with a synthetic PS-EXE poll loop and verify
  block/JIT/precise paths remain equivalent.

Out of scope: changing device timing or scheduler deadlines, modeling hardware
timing beyond the next scheduler event, or skipping loops whose loads have
side effects or whose state changes each iteration.

## Capabilities

### New Capabilities

- (none)

### Modified Capabilities

- `emulator/block-execution`: add wait-loop fast-forward requirement and
  scenarios.

## Impact

- `src/emulator/block_cache.h`, `block_cache.cpp` (candidate flag and builder)
- `src/emulator/bus.h`, `bus.cpp` (pure-read predicate)
- `src/emulator/cpu.cpp` (spin detection in chained/prepared runners)
- `src/emulator/jit_x64.cpp` (spin candidates return to the prepared runner)
- `src/tests/` and `src/tools/benchmark.cpp` (coverage and benchmark)
