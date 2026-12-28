# Proposal

## Why

Castlevania: Symphony of the Night hangs on a black screen after the Now Loading
screen when starting a new save. Its streaming loader copies stage overlays
(such as `ST0.BIN`) into RAM at `0x80180000` with CPU byte stores and then calls
into the newly written code without a FlushCache. The block cache kept the
block compiled from the previous overlay at the same address forever because
the code generation did not change, so stale instructions executed with the
new overlay's registers, corrupting low RAM and the A0/B0 vectors. On hardware
the direct-mapped 4 KiB i-cache line for that address would have been evicted
by intervening instruction fetches, forcing a refetch from RAM.

## What Changes

- Model the R3000's 256 direct-mapped 16-byte i-cache line tags in `CodeCache`
  (index bits [11:4], tag physical address above bit 11).
- A cached block entering execution occupies its lines; when a line was
  replaced by a different tag, the block's cached words are compared against
  RAM and the block is rebuilt if they differ.
- A resident line keeps serving stale instructions after a CPU store, matching
  the documented i-cache behavior.
- Chained interpreter and JIT transitions validate an i-cache epoch so a block
  whose lines were evicted goes through lookup/revalidation.
- Single-step instruction fetches occupy lines too, and code-generation changes
  (FlushCache, DMA invalidation, reset) clear the tags.
- Add a regression test for resident stale lines, block-entry eviction, and
  single-step eviction.

Out of scope: exact cache-fill burst timing, per-word valid-bit behavior, and
changing the DMA/FlushCache invalidation contract.

## Capabilities

### New Capabilities

- (none)

### Modified Capabilities

- `emulator/block-execution`: cached RAM code follows direct-mapped i-cache line
  residency and eviction instead of staying stale indefinitely.

## Impact

- `src/emulator/block_cache.h`
- `src/emulator/block_cache.cpp`
- `src/emulator/cpu.cpp`
- `src/emulator/jit_x64.cpp`
- `src/tests/test_cpu.cpp`
- `src/platform/debug_state_schema.inc`
