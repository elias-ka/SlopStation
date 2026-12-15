# Proposal

## Why

The hardware fastmem path regressed in `77c81cc`: the per-machine guest window
was compacted from a 4 GiB guest-virtual-address window to a 36 MiB
physical-offset layout. Every dynamic JIT access now re-classifies and
translates guest segment aliases and mirror ranges in software, while the
guest-window spec still requires the guest-VA mapping. Fastmem is neutral or
slower than fastmem off in benchmarks and the hot path carries checks the host
MMU fault handler is meant to replace. This change restores true host-MMU
fastmem so the generated access path is direct again, without changing
guest-visible behavior.

Affected subsystem: `platform/guest-window` and the emulator JIT fastmem/bus
surface. Explicitly out of scope: guest-visible CPU/bus semantics, an SMC
page-protection rewrite, mid-block resume trampolines, new device behavior,
non-x86-64 JIT backends, and hosts where the 4 GiB window is unavailable (they
keep the checked fallback).

Hardware references: `ps1_docs/system/memorymap.md` (guest segments and
physical map), `ps1_docs/system/memorycontrol.md` (RAM/BIOS mirror windows and
cache-control), `ps1_docs/cpu/cpuspecifications.md` (memory access costs and
load delay), and `ps1_docs/kernelbios/file-execute-and-flush-cache.md` (flush
contract).

## What Changes

- **Restore the 4 GiB guest-VA window.** Map RAM and BIOS ROM mirrors at their
  KUSEG/KSEG0/KSEG1 guest virtual addresses with shared backing, as the
  original fastmem design requires. Remove the compact physical offsets,
  `BUS_BIOS_WINDOW_BASE`/`BUS_IO_WINDOW_BASE`, and JIT physical-offset
  translation.
- **Stop mapping the scratchpad.** The scratchpad is not directly accessible
  through the window; accesses fault and are completed by the checked bus path
  with the documented one-cycle cost and range checks. I/O, expansion regions,
  the KUSEG hole, and KSEG2 are likewise unmapped guards that fault into the
  checked path.
- **Simplify the JIT fastmem hot path.** Dynamic accesses become a guest-VA
  base load, offset add, alignment test, patchable direct host access through
  the window base, and cycle accounting. Remove per-access segment checks,
  address masking, RAM/BIOS/IO classification, mirror translation, and the
  baked mirror/BIOS spans. Keep the loaded RAM/BIOS cycle-cost distinction
  without a range-classification chain.
- **Hoist `SR.IsC` out of every access.** The scheduled runner does not enter
  generated memory accesses while isolated cache mode is active, and blocks
  that can change `SR.IsC` return to the runner instead of chaining. Isolated
  accesses keep the checked i-cache semantics. Per-access `cop0[SR]` loads and
  tests are removed.
- **Keep fault-driven patching and simplify slow fallbacks.** A fault patches
  the callsite to its checked slow stub, preserves the mapping-generation and
  slow-PC convergence rules, and exercises the existing checked bus path for
  I/O, scratchpad, BIOS writes, misaligned accesses, and unmapped addresses.
  Marked slow-PC blocks call the checked path directly instead of re-emitting
  software region classification.
- **Update tests and measurements.** Restore guest-VA window layout tests,
  cover scratchpad/isolated-mode fault behavior, and measure fastmem on/off on
  the documented workloads.

## Capabilities

### New Capabilities

<!-- None. -->

### Modified Capabilities

- `platform/guest-window`: the window is once again indexed by guest virtual
  addresses over a 4 GiB reservation; scratchpad accesses are not mapped and
  fault through to the checked path.
- `emulator/block-execution`: fastmem accesses rely on window faults for
  non-direct regions instead of per-access software classification, isolated
  cache mode takes the checked path, and scratchpad/BIOS-write faults converge
  to checked slow stubs.

## Impact

Affected code: `src/emulator/machine.cpp`, `src/emulator/bus.h`,
`src/emulator/bus.cpp`, `src/emulator/jit_x64.cpp`, `src/emulator/cpu.cpp`,
`src/tests/test_base.cpp`, and possibly `src/core/guest_window.h` comments.
Guest-visible behavior and cycle counts are unchanged. No new dependencies;
the operating-system reservation, shared backing, and fault-handler mechanisms
already exist. Performance is expected to improve on memory-using JIT code;
the measured fastmem on/off result becomes a validation target rather than a
neutral side note.
