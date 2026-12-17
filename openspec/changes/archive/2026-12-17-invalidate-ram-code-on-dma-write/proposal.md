# Proposal

## Why

Spyro the Dragon loads code overlays into RAM with CD-ROM DMA, then executes
the overwritten addresses without calling FlushCache. Real hardware gets away
with this because the 4 KiB instruction cache evicts the old lines as other
code runs. SlopStation's block cache has 16,384 entries and keeps a cached
block until an explicit flush, so the old block at an overwritten address is
served indefinitely. In Spyro the stale block branches into an old epilogue,
returns via a stack slot already reused as a local variable (`0x1b`), and takes
an address-error exception into the BIOS unresolved-exception loop.

The game reaches the "THE ADVENTURE BEGINS..." loading screen and then hangs;
with the block cache disabled it loads the level correctly.

## What Changes

- Track which 32-bit words of physical RAM have been covered by a built cached
  block (one bit per RAM word in `CodeCache`).
- When a DMA channel writes a RAM word that a cached block covered, advance the
  bus code generation and set the immediate boundary so the block revalidates
  or rebuilds from the new RAM words before its next entry. Existing JIT
  selective invalidation retires stale compiled spans through the same
  generation.
- Keep direct CPU stores to RAM above the first 64 KiB covered by the existing
  guest flush contract: they still do not invalidate until FlushCache.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `emulator/block-execution`: DMA writes over cached RAM code retire the
  affected blocks instead of serving stale instructions forever.

## Impact

- Emulator core: `src/emulator/block_cache.{h,cpp}` and `src/emulator/dma.cpp`.
- Tests: `src/tests/test_base.cpp` covers CD-ROM DMA replacing a cached
  instruction.
- Debug state schema regenerated for the new excluded `CodeCache` pointer.
- No new dependencies, heap allocation, exceptions, or RTTI.
