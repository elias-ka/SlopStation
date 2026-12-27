# Design

`ps1_docs/system/memorymap.md` documents the i-cache as 256 direct-mapped
16-byte lines indexed by address bits [11:4], with a tag holding the physical
address above bit 11. Stores to RAM do not modify cached words, but a later
fetch whose tag differs replaces the line and refetches from RAM.

The block cache previously kept compiled blocks indefinitely unless the code
generation changed (DMA write over marked RAM words or a FlushCache BCC write).
That preserves stale code for games that rely on it, but does not model line
eviction. SotN overwrites an overlay via CPU stores without FlushCache; the
previous overlay's block at the same guest PC stayed valid even though hardware
would have evicted the line long before the new overlay ran.

`CodeCache` now carries the 256 line tags, an epoch counter, the code generation
the tags synchronize with, and an `icache_active` flag used to skip single-step
tag updates before any block exists. The tags live inline in the arena-backed
`CodeCache` (1 KiB), with no per-access allocation. `code_cache_lookup` calls
`code_cache_icache_enter`, which occupies each line spanned by the block's
contiguous instruction words. If all tags already match, the cached block is
returned unchanged and keeps stale instructions after CPU stores. If any tag
differs, its line is refilled from RAM, the epoch advances, and the block's
words are compared with RAM; a mismatch clears the cached block and rebuilds
it from current memory.

Chained interpreter transitions and the JIT chain fast path compare the
predicted block's `icache_epoch` against `CodeCache::icache_epoch`. A changed
epoch falls back to `code_cache_lookup`, which refreshes line state without
rebuilding when only unrelated lines changed. The JIT's speculative return
block lookup uses `code_cache_lookup_hint`, which resolves/rebuilds a block
without occupying lines because hardware does not fetch the return block until
it executes. Single-step fetches call `code_cache_icache_fetch`, occupying one
line without decoding a block. A code-generation change (FlushCache, DMA
invalidation, reset) clears all tags on the next entry.

Approximation: a block spanning multiple 16-byte lines refills all spanned
lines up front and revalidates all its words together if any line missed,
rather than mixing cached and refetched lines. Exact cache-fill burst and
per-word valid bits are not modeled; existing low-RAM and DMA invalidation
paths remain unchanged.
