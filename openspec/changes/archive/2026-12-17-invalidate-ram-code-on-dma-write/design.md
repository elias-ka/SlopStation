# Design

## Context

`ps1_docs/kernelbios/file-execute-and-flush-cache.md` and
`ps1_docs/system/memorymap.md` document that the PS1 has a 4 KiB
instruction cache (256 lines of four words) and that CPU stores do not modify
it; software normally calls FlushCache after writing code. Some games rely on
stale lines until a flush. Spyro's CD-ROM overlay loader instead rewrites code
at a previously executed address via DMA without a later FlushCache, relying on
ordinary execution pressure to evict the old line before the new code runs.
Our store contract deliberately preserves the CPU-store staleness behavior, but
an unbounded block cache turns what would be a short-lived hardware cache line
into permanent stale code.

## Decision

Add a one-bit-per-32-bit-word bitmap of physical RAM to `CodeCache`
(`ram_code_bits`, 64 KiB in the machine's persistent arena). When
`code_cache_build` successfully builds a block in RAM, mark every instruction
word the block covers. When `dma_ram_write_word` writes RAM, call
`code_cache_note_dma_ram_write`: if the written physical word is marked, increment
`bus->code_generation` and raise `bus->immediate`.

Why this shape:

- CPU stores remain untouched, so `test_block_flush` and games that expect
  stale i-cache until an explicit FlushCache keep their documented behavior.
- DMA is outside the CPU store path and is already serviced between blocks;
  retiring only marked words avoids invalidating the whole cache for ordinary
  audio/video DMA buffers.
- Generation checks already drive both cached-interpreter word revalidation and
  JIT selective invalidation/span retirement, so no parallel invalidation path
  is needed.
- Bits left behind after eviction only cause a harmless extra revalidation if
  that RAM word is later written by DMA; no per-block refcount or clearing work
  is needed for correctness.

The bitmap is allocated from the persistent arena at cache init and is
excluded from the debug mirror like other host pointers. `tools/gen_debug_state.py`
regenerates its schema entry and build tag.
