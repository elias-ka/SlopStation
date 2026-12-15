# Proposal

## Why

The GPU device path outside the rasterizer still had order-of-magnitude gaps:
masked VRAM-to-VRAM copies ran one indexed halfword at a time (~660 Mpx/s versus
~18 Gpx/s for an unmasked row copy), CPU-to-VRAM uploads recomputed wrapped
coordinates and cursor state per word, VRAM-to-CPU readback had no contiguous
fast path or batched DMA entry, and display scanout converted one pixel at a
time. These are host-side device costs, not rasterizer work.

## What Changes

- Vectorize untagged masked VRAM-to-VRAM copies with SSE2 on non-conflicting
  row segments while keeping forward scalar order for overlap feedback.
- Add linear cursors for even-width, non-wrapping uploads and readbacks, and a
  batched `gpu_gp0_read_words` entry used by GPU-to-RAM DMA blocks.
- Vectorize 15bpp display rows with SSE2 and convert 24bpp rows in
  three-halfword pixel pairs.
- Fix the bulk upload pixel-tag stride for tagged transfers.
- Split the transfer helpers into focused functions.

Internal optimization, no guest-visible VRAM, register, timing, or display
change (`skip_specs: true`).

## Capabilities

### New Capabilities

- None.

### Modified Capabilities

- None. Transfer wrap, mask-bit, hold/flush, tag, readback, and display rules
  are preserved bit-for-bit.

## Impact

- `src/emulator/gpu.cpp`, `src/emulator/gpu.h`, `src/emulator/dma.cpp`.
- Verification: `slopstation_bench --path transfers` paired runs, randomized
  differential checks against the previous scalar transfer/display rules, GPU
  golden suite 19/19, and ctest 22/22.
