# Changelog

All notable changes to SlopStation are documented here.

## [0.1.4] - 2026-12-21

### Fixed

- Cached RAM code is now invalidated when a DMA transfer overwrites it, fixing games that load code overlays over previously executed code without flushing the cache (for example Spyro the Dragon's overlay loader).
- JIT-compiled `Lwc2`/`Swc2` transfers now check `SR.CU2` and raise the Coprocessor Unusable exception when COP2 is disabled instead of accessing memory or GTE registers.

### Performance

- The block interpreter now executes aligned RAM and BIOS loads and stores directly in the block-state path without a full state round-trip through `Cpu`.
- GPU VBlank deadline calculation is O(1), BIOS cost changes update only BIOS mirror pages, and bus mirror changes update pages in place instead of rebuilding the full page tables.
- The block cache uses recycled per-4 KiB slot tables over a compact cacheable-address lookup, reducing memory usage for cached code.
- Frontend presentation converts directly into a single published frame buffer and uses a single texture copy for packed frames; audio queue tracking uses fewer SDL stream queries.
- JIT registries grow on demand instead of reserving ~3.3 MiB of fixed tables per machine, and GTE register handling is shared between the interpreter and JIT emitters.
- Machine startup avoids redundant zeroing and watch-hash rebuilds, and CPU fetch resolves one page lookup while interrupt checks avoid unnecessary `CAUSE` loads.
