# Design

## Context

See `proposal.md` - Why. The PS1 on-die I/O block at `0x1F801000..0x1F801FFF`
contains the interrupt controller, DMA, GPU, MDEC, timers, SIO0/1, SPU, and
CD-ROM, all within the same 64 KiB `Bus` page. `bus_read_slow`/`bus_write_slow`
call `find_region`, which linearly tests up to 16 `Region` records in
registration order; device handlers then synchronize their device state.
`machine_gpu_read/write` call `machine_sync_gpu_timers`, which advances GPU and
timers together and splits timer advances at scanline crossings. `gpu.cpp`
already has fast transfer/readback/display helpers; the remaining direct CPU
GP0 path goes through `gp0_write`/`copy_word` per word and 24bpp display uses
scalar `display_24_pair`. DMA flows through `dma_run_cdrom`, `dma_run_spu`, and
`dma_run_mdec` word loops.

## Goals / Non-Goals

**Goals:**

- Reduce fixed per-access overhead for device MMIO and GPU status/data paths.
- Keep DMA and display fast paths bit-identical to the existing scalar/word
  helpers.
- Preserve exact trace ordering, fault/error reporting, and register/timing
  semantics.

**Non-Goals:**

- No change to device register maps, masks, command lengths, response queue
  ordering, or bus widths.
- No asynchronous command queue or DMA timing rewrite.
- No rasterizer or SPU voice algorithm changes.
- No new heap allocation; any LUT/cache state lives in `Bus`/`Machine`/device
  structs in the persistent arena.

## Decisions

### D1. Hot I/O region LUT

Build an arena-owned, read-only-after-init lookup table in `Bus` for the hot
on-die I/O block (`0x1F801000..0x1F801FFF`). Because all hot handcrafted devices
start on 16-byte boundaries, use a 256-entry `u8` table indexed by
`(paddr - 0x1F801000) >> 4`, storing `region index + 1` (0 means no hot entry).
Populate it after all `bus_register` calls in registration order so specific
device regions win over the generic `0x1F801000` handler, matching
`find_region`. A slow access consults the LUT first; if it hits, dispatch with
the same region kind/base/offset rules as today, and otherwise fall back to the
existing linear scan (expansion ports, non-hot regions, and unaligned/outside
addresses). Keep `machine_io_locked` and generic `machine_io_read/write`
handling unchanged. Byte/halfword and partial-word write behavior stays in the
existing handlers; the LUT only replaces region discovery.

### D2. GPU access sync without unrelated timer work

`machine_gpu_read/write` need current GPU state (scanline/VBlank/field parity,
DFE/interlace fields) before the access. They do not need timer counters
advanced unless timers consume GPU edges or a timer read/event is due. Introduce
separate cursors or flags in `Machine` so:

- GPU device access advances the GPU to `cpu.cycles_total` using the existing
  inline accumulator fast path / `gpu_step`, without calling `timers_step` or
  `raise_timer_interrupts` when no timer needs GPU hblank/VBlank edges;
- timer access/event servicing advances the GPU first (when timers need edges),
  then advances timers with the exact hblank/VBlank tick counts as today;
- cached `timers_need_gpu_edges` is refreshed whenever timer modes/gating or
  reset state change, and the general scheduler keeps its exact combined path
  when the predicate is true.

This preserves the documented scanline/VBlank/timer edge alignment in
`ps1_docs/system/timers.md` and `ps1_docs/gpu/timings.md` while removing
unrelated timer work from every GPU register poll. Keep an assert/validation
mode that checks combined versus split advancement on tests.

### D3. Direct GPU upload/readback and 24bpp display

- Inline the unmasked/untagged even-width `copy_fast` upload path in
  `gp0_write`/`gpu_gp0_write` (single-word CPU stores) and make `gpu_read`'s
  fast readback path as tight as the batched DMA helper; avoid recomputing
  transfer-invariant conditions per word. Keep `copy_word_pair`/halfword hold
  logic for odd widths, masks, tags, and right-edge wraps, and keep the existing
  bulk `gpu_gp0_write_words`/`gpu_gp0_read_words` entry points.
- Preserve `gpu_stats` accounting needed by `--path transfers` checks.
- Vectorize `display_row_24` with SSE2 for contiguous pairs: load three
  contiguous halfwords for two pixels, unpack/shuffle the R/G/B bytes into two
  ARGB8888 pixels, and use the scalar `display_24_pair` fallback only for the
  odd tail and right-edge wrap. Verify against `display_pixel_24` for all row
  offsets, widths, and wrap positions.

### D4. Bulk device DMA transfers

Add chunk helpers to the CD-ROM, MDEC, and SPU transfer APIs (coordinate the
SPU helper with `speed-up-spu-mixer` so one implementation is shared):

- CD-ROM: when `data_remaining` words are available in the linear data window
  and the destination stays inside a RAM mirror window, copy contiguous runs
  into RAM and update `data_pos`/MADR in one step; preserve sector data
  boundaries, `data_request` handling, sync-mode updates, and underflow warning.
- MDEC: copy contiguous decoded output bytes as words from `output` starting at
  `output_read` when enough output exists; on input direction copy contiguous
  RAM words into the MDEC input buffer if below capacity; preserve status/busy,
  partial-word, and `mdec_wait` retry behavior.
- SPU: use the contiguous transfer helpers while respecting 512 KiB RAM wrap and
  transfer mode gating.
- Keep the existing word helpers as the fallback at wrap boundaries, budget
  limits, masks/odd lengths, and traced runs. DMA channel completion,
  interrupts, and `MADR`/`BCR` sync-mode updates remain in the existing channel
  code after the transfer.

### D5. Memory and lifetime

The I/O LUT is 256 bytes allocated from the persistent arena in `Bus` or a
fixed `Bus` array initialized in `bus_init`/`bus_register`; no per-access
allocation. GPU transfer/readback cursors and display scratch remain in
`Gpu`/stack. New Machine cursor/predicate fields are plain struct fields.
No new threads or host resources are introduced.

## Risks / Trade-offs

- [I/O LUT misses registration-order or locked-range behavior] -> Build the LUT
  from the same registered region list in the same order and test every hot
  device plus locked gaps byte/word accesses; keep the linear fallback for
  anything outside the hot window.
- [GPU/timer decoupling shifts an hblank/VBlank timer edge] -> Cache the
  predicate from the timer state and use the combined exact path whenever GPU
  edges are consumed; assert/test combined and split advancement over timer
  mode combinations and GPU scanline deadlines.
- [Direct GP0/24bpp fast path changes transfer/display data] -> Reuse the
  existing bulk helper semantics for transfer state, differential-test against
  the scalar/word path for wrap/mask/tag/24bpp cases, and keep golden GPU tests
  green.
- [DMA chunk copy skips a fault/budget/trace check] -> Bound every chunk by
  RAM window/buffer capacity and remaining word budget; fall back to the
  existing word loop whenever tracing is on or conditions are not provable.
  Add randomized transfer differential tests.
- [SPU helper duplication] -> Share the implementation with the SPU change or
  land that helper first to avoid two transfer implementations.

## Migration Plan

Land in independent commits: (1) hot I/O LUT, (2) GPU/timer sync split with
validation, (3) direct GPU transfer/display fast paths, (4) DMA chunk helpers
(coordinated with SPU change). Each keeps the existing fallback and can be
reverted independently.
