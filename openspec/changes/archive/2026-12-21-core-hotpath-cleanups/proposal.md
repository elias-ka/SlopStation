# Proposal

## Why

Second batch of audit follow-ups for the emulator core:

- Every load/store in the block interpreter fell through the `BlockState` →
  `Cpu` slow path, saving and restoring the whole block state around the cache
  dispatch.
- `bus_set_ram_mirror_size` / `bus_set_bios_mirror` rebuilt and zeroed both
  512 KiB page tables on every DRAM_CTRL/DEV2 change, and `bus_register`
  rebuilt them once per device during machine creation.
- `cpu_step` resolved the fetch page twice (cycles then instruction) and
  loaded CAUSE before checking whether SR.IEC/mask could even request an
  interrupt.
- `JitContext` embedded 3.3 MiB of fixed span/site/slow-PC arrays per machine,
  all zeroed at creation even for sessions that compile few or no blocks.
- CPU instruction/GTE register semantics were duplicated across the
  interpreter, the cached-op executor, and the JIT GTE emitters.

## What Changes

- Add a fast aligned memory-op path in `block_run_ops` for Lb/Lbu/Lh/Lhu/Lw
  and Sb/Sh/Sw when isolated mode is off and the page table entry exists,
  falling back to the existing cold path for faults, devices, misalignment, or
  isolated-cache accesses.
- Update RAM and BIOS mirror page entries and costs in place in the mirror
  setters, and stop rebuilding page tables on `bus_register`.
- Resolve the fetch page once in `cpu_step` for both cycle cost and word load,
  and early-return from `check_interrupt` without loading CAUSE when IEC/mask
  are clear.
- Grow JIT span, callsite, and slow-PC registries geometrically from small
  initial capacities in the machine arena instead of embedding fixed arrays in
  `JitContext`.
- Add shared `GteRegAccess` descriptors for GTE data/control register layout
  and behavior, and use them from both `gte.cpp` accessors and the JIT GTE
  emitters. Remove the redundant `cpu_jit_execute_cached` executor in favor of
  the existing instruction handler path for cold block ops.

## Capabilities

None; intended guest behavior is unchanged.

## Impact

- `src/emulator/bus.cpp`, `cpu.{h,cpp}`, `gte.{h,cpp}`, `jit_x64.cpp`
- No new dependencies, heap allocation, exceptions, or RTTI.
- Hardware behavior remains per `ps1_docs/system/memorycontrol.md`,
  `ps1_docs/system/memorymap.md`, `ps1_docs/cpu/cpuspecifications.md`, and
  `ps1_docs/cpu/gte/geometrytransformationenginegte.md`.
