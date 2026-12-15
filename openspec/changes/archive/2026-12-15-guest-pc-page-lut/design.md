# Design

## Context

See `proposal.md` - Why. `CachedBlock` lives in a fixed table of
`BLOCK_CACHE_BLOCKS` slots. Lookup selected a slot with
`(pc * 0x9E3779B1u) >> 18`, and rebuilds reused that slot. `JitContext` has a
span-retire/reclaim path, and the churn test used a deliberate hash collision
to drive repeated eviction/recompilation.

## Decisions

### D1 - Page LUT layout

`CodeCache` owns a `u16` array of `BLOCK_PAGE_LUT_SIZE` entries, allocated
from the machine arena by `code_cache_init`. The index is:

```text
segment = pc >> 29; segment_index = 0 for KUSEG, 1 for KSEG0, 2 for KSEG1
page = segment_index * (0x20000000 >> 16) + ((pc & 0x1FFFFFFF) >> 16)
```

Each entry is the head index of a singly linked list of resident `CachedBlock`
slots in that page, terminated by `BLOCK_NO_INDEX`. `CachedBlock::page_next`
stores the next slot index. The 48 KiB table is arena-owned with the block
table and is initialized in `code_cache_init`.

### D2 - Lookup, allocation, and in-place rebuild

`block_find` walks only the target page chain and compares `block->pc`.
`code_cache_lookup` keeps the existing generation, word, mapping, trace, and
low-RAM validation; when validation fails it rebuilds the found slot in place
(`resident = true`), preserving `BLOCK_FLAG_RESIDENT` and its chain links.
`code_cache_build` retires any old `jit_span_rx` before clearing JIT metadata.

When no resident block exists, `block_alloc` pops a free slot from an
initialized free chain. If the free chain is empty, a round-robin cursor
selects a slot, `block_unlink` removes it from its old page chain, and
`code_cache_build` retires its old span before publishing the new block.
`block_insert` links a newly built non-empty block at the page head. A failed
build returns an allocated slot to the free chain.

Trace/low-RAM/write-SR flags are recomputed during in-place rebuild; the
resident bit is preserved. JIT invalidation loops still scan the fixed slot
table and clear compiled fields, leaving resident IR membership intact.

### D3 - Test update

The span churn test previously asserted that the two deliberate hash-collision
PCs recompiled at least 20 times across 24 rounds. With page-keyed lookup they
should stay compiled once encountered, with only the normal slow-path boundary
block adding one initial compilation. The test now verifies the compile count
stays bounded (between 2 and 4) across all rounds, proving no per-entry churn.

## Risks / Trade-offs

- [Additional 48 KiB LUT per machine] -> small compared with the 7 MiB block
  table and released with the machine arena.
- [Unlink walk is O(blocks in page)] -> pages contain few resident blocks and
  unlink occurs only on slot eviction/new allocation.
- [Eviction can target a block currently referenced by a running chain]
  -> existing retire blacklists the old span until the next safe-point reclaim;
  a stale prediction is rejected by its chain-entry check.
- [Build failure or empty block slot] -> new non-empty blocks only insert after
  successful construction; failed new slots return to the free chain.
