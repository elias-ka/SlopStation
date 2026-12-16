# Proposal

## Why

The page-chain block lookup added a linear scan over every resident block in
a 64 KiB page. Game code has many blocks concentrated in a small number of
code pages, so each lookup scanned hundreds of blocks. Crash Bandicoot's
1200-field headless run regressed from ~1.1 s to ~5.2 s and JIT execution-core
throughput dropped roughly 4x because chain misses and runner dispatches paid
this O(blocks-per-page) scan repeatedly.

## What Changes

- Replace per-page linked block chains with lazily allocated per-page direct
  slot arrays: each 64 KiB page gets a 16,384-entry `u16` block-slot LUT indexed
  by the instruction's low 16 address bits (`(pc & 0xFFFF) >> 2`).
- Allocate the 32 KiB page slot array from the machine arena on the first block
  inserted into that page; `CodeCache` keeps the page-pointer LUT and arena
  pointer.
- Lookup, insert, unlink, and in-place rebuild become O(1) exact slot accesses.
  Eviction/unlink clears the page's slot for the old PC; failed/free blocks
  retain the existing free chain via `page_next`.
- Keep the existing block-generation validation, low-RAM revalidation, JIT
  invalidation, and trace behavior unchanged.

## Risks / Trade-offs

- [Arena usage grows only for pages that contain compiled blocks] -> used
  pages cost 32 KiB each; unused pages cost only a null pointer.
- [Direct slot array must be kept coherent with eviction and rebuild] -> unlink
  clears the old PC slot and insert writes the exact PC slot; rebuild-in-place
  keeps the slot while resetting block metadata.
- [Large worst-case page count] -> 960 possible cacheable alias pages × 32 KiB
  is bounded and only realized for pages actually holding blocks.
