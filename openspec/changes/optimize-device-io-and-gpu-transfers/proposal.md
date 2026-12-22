# Proposal

## Why

GPU host transfers and device I/O still carry avoidable per-access host work.
The current `slopstation_bench --path transfers` results show bulk GP0 DMA
upload at ~6.7 Gwords/s versus ~210 Mwords/s for direct CPU GP0 uploads, and
per-word readback at ~234 Mwords/s versus the batched DMA read path. Every GPU
register access re-enters `machine_sync_gpu_timers`, which advances both GPU and
timers and recomputes timer gating even when no timer consumes GPU edges. Generic
device accesses use a linear scan over `Bus::io[16]`; the remaining 24bpp display
conversion is scalar; and CD-ROM, SPU, and MDEC DMA loops move one word at a
time through byte/word helpers.

These costs are paid by games in every frame (status polling, GP0 command
writes, texture/sprite uploads, CD streaming, FMV transfers, and scanout) and
are distinct from software rasterization and CPU execution.

## What Changes

- Add a compact fast lookup table for the hot on-die I/O block so device
  reads/writes resolve their bus region/handler without the linear `find_region`
  scan, while preserving locked-range faults, partial-word latching, trace hooks,
  and region registration order.
- Split GPU-access time synchronization from timer advancement: GPU register
  reads/writes advance the GPU to the current cycle without stepping timers or
  running timer gating work when timers do not consume GPU hblank/VBlank edges;
  timer reads/events still synchronize the required GPU edges exactly. Cache the
  timer-needs-GPU-edge predicate in `Machine` and keep event servicing aligned.
- Add fast paths for direct CPU GP0 uploads and CPU GPUREAD readback (avoiding
  unnecessary per-word dispatch/state work), keeping the existing bulk DMA
  upload/readback paths and exact hold/flush/mask/tag/wrap semantics.
- Vectorize 24bpp display row conversion in pairs (with the existing scalar
  wrapped/tail fallback); 15bpp display already has an SSE2 path.
- Replace per-word CD-ROM, MDEC, and (coordinated with the SPU change) SPU DMA
  loops with contiguous chunk copies where the transfer stays within one RAM
  window/buffer and the transfer budget, preserving sync-mode MADR/BCR updates,
  wrap behavior, byte/word ordering, tracing, and bus error checks.
- Add transfer/display/device differential and benchmark coverage for each
  path.

Explicitly out of scope: rasterizer/polygon/rectangle/line changes, SPU voice
mixing internals, JIT slow-memory continuation, scheduler wakeup policy, new
device timing or register semantics, and command FIFO/renderer architecture.

Affected subsystem: bus device dispatch (`src/emulator/bus.cpp`,
`src/emulator/bus.h`), machine device synchronization (`src/emulator/machine.cpp`),
GPU host paths/display (`src/emulator/gpu.cpp`, `src/emulator/gpu.h`), DMA
device loops (`src/emulator/dma.cpp`), and CD/MDEC transfer helpers
(`src/emulator/cdrom.cpp`, `src/emulator/mdec.cpp`).

Hardware references: `ps1_docs/system/iomap.md`,
`ps1_docs/system/memorymap.md`, `ps1_docs/system/memorycontrol.md`,
`ps1_docs/system/dmachannels.md`, `ps1_docs/gpu/memory-transfer-commands.md`,
`ps1_docs/gpu/display-control-commands-gp1.md`,
`ps1_docs/gpu/video-memory-vram.md`, and `ps1_docs/gpu/status-register.md`.

## Capabilities

### New Capabilities

- None. This is an internal host-path performance change with no guest-visible
  register, transfer, display, or timing change; `.openspec.yaml` sets
  `skip_specs: true`.

### Modified Capabilities

- None.

## Impact

- `src/emulator/bus.cpp`, `src/emulator/bus.h`: hot I/O dispatch LUT, region
  lookup helpers, preserve slow fallback.
- `src/emulator/machine.cpp`, `src/emulator/machine.h`: separate GPU/timer
  sync cursors/flags and cached timer-GPU dependency.
- `src/emulator/gpu.cpp`, `src/emulator/gpu.h`: direct GP0 upload/readback
  fast paths, 24bpp display row conversion.
- `src/emulator/dma.cpp`: contiguous CD-ROM/MDEC/SPU DMA transfer chunks.
- `src/emulator/cdrom.cpp`, `src/emulator/mdec.cpp`, `src/emulator/spu.cpp`:
  bulk word-copy helpers used by DMA where applicable.
- `src/tools/benchmark.cpp` and tests: transfer/display/device verification.
