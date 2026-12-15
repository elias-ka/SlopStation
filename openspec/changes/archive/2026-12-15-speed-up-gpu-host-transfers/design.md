# Design

## Context

`src/emulator/gpu.cpp` performs VRAM transfers and scanout on the host. The
archived rasterizer speedup removed software rasterization from the hot path,
leaving these host operations as the remaining GPU-side CPU cost. Profiling the
`--path transfers` microbenchmark showed masked copies at ~660 Mpx/s while
plain disjoint row copies were ~18 Gpx/s, and display row conversion was
scalar.

## Goals / Non-Goals

- Improve GPU device/transfer/scanout host paths by an order of magnitude where
  the remaining work is avoidable.
- Preserve every guest-visible result and all masking, wrap, overlap,
  odd-width hold, tag, and display conversion semantics.
- Non-goals: rasterizer changes, timing changes, new renderer, new allocation,
  or command FIFO.

## Decisions

### D1 - SSE2 masked row copy

`copy_row_masked` processes eight u16 pixels with SSE2. Bit 15 is the sign bit,
so `_mm_cmplt_epi16(dst, 0)` selects protected destination pixels; `mask_set`
ORs `0x8000` into accepted source pixels. Untagged segments use the vector path
when a destination write cannot feed an unread source halfword; forward
conflict segments and tagged/masked ordered cases use `copy_row_ordered`.
Unmasked segments use `mem_copy`/`mem_move` after conflict checks. Wrapped
copies split each row at both right-edge boundaries and reuse the same
`copy_segment` policy.

### D2 - Linear upload/read cursors and batched DMA readback

`begin_upload` selects `copy_fast` for unmasked, untagged, even-width uploads
that do not cross the VRAM right edge. One word is one adjacent pair in the
same row, so the cursor advances a linear index and decrements remaining row
pairs, with a row wrap at the bottom edge. The generic cursor/hold path stays
unchanged for odd widths, masks, tags, and right-edge wraps.

`begin_read` selects the symmetric `read_fast` path for even-width reads with
no right-edge wrap. `gpu_gp0_read_words` emits exactly the words of repeated
`gpu_read(gpu, 0, 4)` calls and copies contiguous row runs directly into RAM;
the DMA GPU block path uses it for device-to-RAM runs when trace hooks are off,
matching the existing to-device batching gate.

### D3 - Display row conversion

15bpp rows convert eight pixels per SSE2 iteration: unpack RGB555 lanes,
expand each 5-bit channel to 8 bits with `(v << 3) | (v >> 2)`, form the
little-endian BG/RA 16-bit lanes, and interleave them into ARGB8888. Rows split
at the VRAM right edge. 24bpp rows convert two pixels from three contiguous
halfwords, falling back to the shared wrapped single-pixel helper only for the
unpaired tail or right-edge wrap.

### D4 - Tagged bulk upload stride

Bulk upload writes `pixel_tags` indexed by pixel, while the VRAM index is a
halfword index. The tag pair for word `i` therefore lives at `index + i * 2`,
not `index + i`; the previous stride overwrote neighbouring tags and left
alternate pixels untagged.

## Measured Result

Saved pre-change `slopstation_bench`, alternating five-pair median on
`--path transfers` (Mpx/s for pixel cases; upload shown as Mwords/s):

| Case | Baseline | Candidate | Ratio |
| --- | ---: | ---: | ---: |
| 1 MB upload | ~198 Mwords/s | ~280 Mwords/s | ~1.4x |
| masked copy | ~665 Mpx/s | ~7.7-9.6 Gpx/s | ~12-14x |
| vram readback (per word) | ~239 Mwords/s | ~303 Mwords/s | ~1.3x |

Additional microbenchmarks (same final core):

- Batched `gpu_gp0_read_words` versus repeated per-word `gpu_read`: ~40x
  (full-VRAM readback, used by DMA2 device-to-RAM).
- 15bpp `gpu_display_row` versus the previous scalar conversion: ~6.1x
  (484 -> 2957 Mpx/s at 640x480).
- 24bpp row conversion versus previous scalar conversion: ~2.1x
  (565 -> 1191 Mpx/s at 640x480).

Correctness:

- `slopstation_test_gpu --manifest roms/tests/gpu_tests.txt`: 19/19 pass.
- `ctest --test-dir out/build/x64-windows -R slopstation`: 22/22 pass.
- Randomized differential checks: 400 copy cases (all mask/tag/wrap/overlap
  combinations), 300 upload cases (word-at-a-time and bulk, odd widths,
  masks/tags), 300 readback cases (per-word and mixed batch boundaries), and
  ~100k display row configurations compared against the single-pixel path.
- `slopstation_bench --path transfers` checksum `80b40000` and all ok lines
  unchanged.

## Risks / Trade-offs

- The SSE2 masked path relies on the conflict predicate to avoid changing
  forward overlap feedback; differential fuzz includes overlapping and wrapped
  rectangles.
- Readback batching mirrors the existing DMA trace-off gate; traced runs keep
  word-by-word device tracing.
- Per-word upload/readback remain bounded by the public call/status contract;
  the large wins are masked copy, DMA readback, and display conversion.
