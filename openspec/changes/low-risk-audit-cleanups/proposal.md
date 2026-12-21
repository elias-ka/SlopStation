# Proposal

## Why

A codebase audit found several low-risk hot-path and cleanup opportunities that
do not change intended guest behavior:

- The scheduled GPU deadline query scans forward scanline by scanline to find
  the next VBlank rising edge, even though the edge is determined by Y1/Y2.
- Changing BIOS access cycles rebuilds the entire virtual-address cost table
  instead of updating only the BIOS page entries.
- The SPU clocks its noise LFSR and binds a CD audio source even when no voice
  uses noise or no disc is mounted.
- Machine startup zeroes several large buffers twice (arena zeroing followed by
  device init/reset), and the block cache zeroes its 7.6 MiB block array plus
  page tables that are immediately initialized/zeroed again.
- A machine comment still cites 256 cycles while the constant is 768.
- Debug region backing-buffer lookups duplicate the debug region address table
  as hardcoded base addresses in two platform files.

## What Changes

- Compute `gpu_next_vblank_cycles` in O(1) from the clamped Y2 edge and the
  current scanline, preserving the field-wrap fallback and existing deadline
  semantics.
- Patch only BIOS mirror cost entries in `bus_set_bios_cycles`.
- Clock the SPU noise LFSR only while the noise voice mask is non-empty, and
  install the CD audio callback only when a disc is present.
- Remove redundant startup zeroing in bus tables, block cache storage, VRAM and
  SPU RAM while keeping explicit init of every field read before write.
- Correct the stale `MACHINE_DEVICE_BATCH_CYCLES` comment with the archived
  design path and current deadline scheduler behavior.
- Give buffer debug regions an explicit `DebugBuffer` identity and expose
  `debug_state_region_buffer`, removing duplicated base-address switches from
  debug state and the debug server.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

None. Guest-visible behavior and debug state layouts are unchanged.

## Impact

- `src/emulator/{gpu,bus,spu,machine,block_cache}.{h,cpp}`
- `src/platform/{debug_state,debug_server}.{h,cpp}` and `debug_state.cpp`
- `src/tests/test_base.cpp` deadline and bus cycle coverage
- No new dependencies, heap allocation, exceptions, or RTTI.
- `ps1_docs/gpu/display-control-commands-gp1.md` and
  `ps1_docs/system/memorycontrol.md` remain the hardware references.
