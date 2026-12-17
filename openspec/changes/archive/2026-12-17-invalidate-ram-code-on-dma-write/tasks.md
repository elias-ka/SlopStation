# Tasks

## 1. Implementation

- [x] 1.1 Add a physical-RAM word bitmap to `CodeCache` and mark words when a cached block is built from RAM.
- [x] 1.2 Add `code_cache_note_dma_ram_write` and call it from `dma_ram_write_word` so DMA writes over marked words advance code generation and set the immediate boundary.
- [x] 1.3 Regenerate `src/platform/debug_state_schema.inc` with `python tools/gen_debug_state.py`.

## 2. Verification

- [x] 2.1 Add a regression test that CD-ROM DMA replaces a cached instruction and the rebuilt block executes it; run `slopstation_test`.
- [x] 2.2 Build `slopstation_cli` and verify Spyro reaches gameplay past "THE ADVENTURE BEGINS..." with the default build.
- [x] 2.3 Run `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.
