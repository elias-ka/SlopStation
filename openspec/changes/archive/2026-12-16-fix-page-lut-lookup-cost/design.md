# Design

## Context

See `proposal.md` - Why. `4f2caf0` introduced a page LUT whose entries were
heads of linked lists of resident blocks. Correctness was fine, but a game
code page can hold hundreds of basic blocks, and every lookup walked that list.
The game benchmark showed the regression immediately (5.2 s vs 1.1 s for 1200
fields at JIT on).

## Decisions

### D1 - Direct per-page slot array

Define `BLOCK_PAGE_SLOT_COUNT = 0x10000 / 4 = 16384`. `CodeCache` stores
`u16** block_pages` with `BLOCK_PAGE_LUT_SIZE` (3 aliases × 8192 pages) null
pointers, plus an arena pointer for lazy allocation.

`block_find` computes the segment/page index as before, looks up the page's
slot array, and returns the block at `slots[(pc & 0xFFFF) >> 2]` with a debug
PC check. No page-chain traversal remains.

### D2 - Lazy allocation and coherent insert/unlink

On first insert into a page, `block_insert` allocates
`BLOCK_PAGE_SLOT_COUNT` `u16` entries from the machine arena and initializes
them to `BLOCK_NO_INDEX`. It writes the block slot index into the exact PC slot.
`block_unlink` clears that slot only when it still names the evicted block,
clears `BLOCK_FLAG_RESIDENT`, and leaves the free-chain link/bookkeeping
unchanged. In-place rebuilds keep the exact slot and reset block metadata as
before. Failed new builds return their slot to the free chain.

The small `page_next` field on `CachedBlock` remains as the free-list link and
is no longer used to chain page residents.

## Risks / Trade-offs

- [Per-used-page 32 KiB allocation] -> code pages are limited and only used
  pages allocate; unused pages have only a null pointer in the 192 KiB pointer
  table.
- [Slot clearing correctness on eviction/rebuild] -> unlink clears the old
  PC's slot for the same page, and tests exercise colliding/churned blocks and
  fastmem invalidation.
- [Behavioral compatibility] -> the page/slot indexing preserves exact around-
  alias/hole separation and existing block validation rules.
