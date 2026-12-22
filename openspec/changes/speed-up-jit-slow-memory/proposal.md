# Proposal

## Why

The JIT fastmem window maps only main RAM and BIOS ROM. Scratchpad accesses,
device/MMIO accesses, and faulting or misaligned accesses take the slow
`emit_slow_memory` path, which ends the block and returns to the C scheduler on
every access (`src/emulator/jit_x64.cpp`, `src/emulator/machine.cpp`). After a
first fault, the guest PC is permanently marked slow, so recompiled blocks keep
emitting the slow stub. The PS1 scratchpad is 1 KiB at the very top of KUSEG
(`1F800000h`) and is used constantly for hot data, and games also poll and write
GPU, DMA, timer, and interrupt registers from JIT code. Every scratchpad or MMIO
access currently tears down the JIT root frame, redoes block lookup, and for a
device store forces a full `machine_service_immediate` scheduler pass.

This is the largest remaining JIT-level bottleneck on real game code and the
main reason the JIT ceiling measured on a pure-ALU benchmark does not translate
to scratchpad/MMIO-heavy workloads.

## What Changes

- Map the two architecturally valid scratchpad views (`1F800000h` and
  `9F800000h`, KUSEG/KSEG0) into the 4 GiB guest window with a dedicated 64 KiB
  backing page. Keep the first 4 KiB read-write and protect the rest of the
  64 KiB page, including the I/O block at `1F801000h` and the KSEG1 alias
  `BF800000h`, as non-accessible guards. The checked bus path remains the
  fallback when the window or page protection is unavailable.
- Add slow-memory continuation stubs: an ordinary slow load or store (scratchpad
  fallback, MMIO read, unaligned or faulting access) executes the checked bus
  helper and resumes the current block instead of forcing a root-frame return.
  Block exit remains for exceptions, delay-slot/control-flow boundaries, watch
  stops, and stores whose ordering requires scheduler intervention.
- Classify device stores so only writes that need scheduler work (DMA start,
  CD-ROM command/queue transitions, IRQ-line changes, and other ordered effects)
  set the immediate boundary. GPU GP0/GP1 writes perform their required GPU/timer
  sync and latched-IRQ update in the handler and can keep executing the block.
- Replace the linear `slow_pc_contains` scan with an arena-owned open-addressed
  set over guest PCs, preserving the existing fallback checked-path emission for
  PCs that faulted under the current mapping.
- Extend the JIT/bench verification surface with scratchpad and MMIO differential
  workloads and paired measurements of the JIT path.

Explicitly out of scope: changing guest-visible bus, scratchpad, I/O, cycle, or
exception semantics; width/alignment rules; isolated-mode cache behavior; new
device side effects; implementing additional CPU instructions in the JIT; and
changing the host memory-map abstraction itself.

Affected subsystem: guest memory window and bus (`src/emulator/machine.cpp`,
`src/emulator/bus.cpp`, `src/core/guest_window.h`, platform mapping code) and the
x64 JIT (`src/emulator/jit_x64.cpp`, `src/emulator/jit_encoder.h`,
`src/emulator/cpu.cpp`).

Hardware references: `ps1_docs/system/memorymap.md` (scratchpad and KSEG1
restriction, I/O map), `ps1_docs/system/memorycontrol.md`, and
`ps1_docs/cpu/cpuspecifications.md` (load/store costs, alignment, isolated
cache mode).

## Capabilities

### New Capabilities

- None. This is an internal performance change with no guest-visible behavior
  change; `.openspec.yaml` sets `skip_specs: true`.

### Modified Capabilities

- None.

## Impact

- `src/emulator/machine.cpp`: scratchpad window views, failed-window fallback.
- `src/core/guest_window.h`, `src/core/win32_base.cpp`, `src/core/posix_base.cpp`:
  view mapping and sub-page protection support.
- `src/emulator/bus.cpp`, `src/emulator/bus.h`: data access fast path for
  scratchpad views while keeping fetch rejection and checked fallback.
- `src/emulator/jit_x64.cpp`, `src/emulator/jit_encoder.h`: continuation stubs,
  JIT-visible slow-path status, device-store classification, slow-PC set.
- `src/emulator/cpu.cpp`, `src/emulator/machine.cpp`: helper entry contract and
  immediate-device boundary handling.
- `src/tools/benchmark.cpp` / tests: scratchpad and MMIO differential coverage.
