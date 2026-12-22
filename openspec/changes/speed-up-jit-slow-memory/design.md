# Design

## Context

The guest window currently maps RAM aliases and BIOS aliases only
(`machine_map_guest_window` in `src/emulator/machine.cpp`). Host pages are
4 KiB, while the scratchpad is 1 KiB sharing the same host page as the I/O block
at `1F801000h` and the invalid tail `1F800400h..1F801FFFh`; mapping that page
read-write would expose the tail/I/O bytes and charge the wrong data cycles.
Scratchpad data therefore stays in the arena-backed `Bus::scratch` pointer and
is served by a fault-driven JIT stub instead. `guest_window.h` still drives
the 4 GiB guest-VA window for RAM/BIOS. The checked bus rejects scratchpad
instruction fetch (`bus_fetch_slow`) and handles `SR.IsC` isolated accesses
before any window lookup.

`JitEmitState` previously emitted a slow access stub only as a block-exit path.
`JitContext::slow_pcs` was a linear array, and the fault handler marked every
faulting PC there. `cpu_jit_step_op` returned a single bool, so compiled code
could not distinguish a completed checked access from an exception or an
immediate device boundary.

## Goals / Non-Goals

**Goals:**

- Make scratchpad data accesses direct host accesses without exposing I/O bytes.
- Keep hot JIT blocks running after ordinary slow loads/stores, including MMIO
  reads and non-order-critical device writes.
- Remove linear slow-PC membership from compile-time and fault-path work.
- Preserve all guest-visible state, cycles, exceptions, load-delay behavior,
  bus faults, ordering, and trace ordering.

**Non-Goals:**

- No new device emulation or timing changes.
- No JIT code generation for currently helper-backed non-memory instructions.
- No 4 GiB window requirement for platforms or hosts that cannot provide it;
  those keep the checked path and the existing slow-stub fallback.
- No asynchronous device execution; ordering is preserved by declaring which
  stores still need an immediate scheduler boundary.

## Decisions

### D1. Fault-driven scratchpad direct stub

Keep `Bus::scratch` in arena storage and leave the scratchpad unmapped in the
guest window. A valid scratchpad access then faults through the host guard on
the first execution of a callsite. `handle_fault` computes the guest VA from
the fault address and checks the exact 1 KiB range:

```
(guest_va & 0x7FFFFC00h) == 1F800000h
```

That predicate accepts only KUSEG `1F800000h..1F8003FFh` and its KSEG0 mirror
`9F800000h..9F8003FFh`; it excludes the shared-page I/O/tail and the KSEG1
alias `BF800000h`. Valid scratchpad faults patch the slot to a per-op scratch
stub (a second offset stored in `JitCallsite`); other faults patch to the
existing checked slow stub and mark `slow_pcs`.

The scratch stub re-checks the guest VA at runtime because the same guest
instruction may later execute with a different base value:

- valid range: mask the offset to `0x3FF`, load `Bus::scratch` through the JIT
  `rbp` bus pointer, perform a width/sign-correct load or store, and jump to
  the normal load-commit or resume point. Scratchpad data costs one cycle, so
  loads skip the RAM/BIOS data-cost adjustment;
- invalid range (tail/KSEG1/I/O): jump to the checked slow stub, which raises
  the documented fault or runs the device access.

Only call sites that actually touched the scratchpad pay this range check; no
per-access scratch check is emitted on ordinary RAM/BIOS accesses. Scratchpad
instruction fetches remain non-cacheable and rejected by
`bus_fetch_slow`/`bus_fetch_is_cacheable`, and the checked bus path remains the
fallback when no guest window exists.

### D2. Slow-memory continuation stubs

`cpu_jit_step_op` returns `JitStepResult` (`Continue`, `Immediate`,
`Exception`) so generated code distinguishes a completed access from a
scheduler/exception exit. The slow helper still executes the exact interpreter
bookkeeping and commits pending loads according to `BLOCK_LOAD_*`; generated
code then:

- exits to the shared return epilogue on `Immediate` or `Exception`;
- for the final op in the block, clears `in_delay_slot` and jumps to the block
  tail (the helper already advanced `pc`/`next_pc`/`current_pc`, including for
  a branch delay slot);
- for a middle op, reloads the post-op guest register cache from `Cpu::gpr[]`
  and jumps to the continuation label after the access;
- keeps the checked inline path used by no-window/`slow_pc` blocks: it spills
  the cache, calls the helper, and continues with an empty cache rather than
  returning to the scheduler.

The fault-patched dynamic slow stub preserves this same contract. This covers
ordinary slow loads/stores, scratchpad fallback, unaligned or faulting
accesses, and load-delay successors without changing `Current_pc`, delay-slot
flags, `PendingLoad`, or cycle totals.

### D3. Device-store immediacy classification

`Region` carries an `immediate_write` policy, defaulting to true for existing
device registrations (DMA, CD-ROM, timers, SPU, MDEC, generic I/O, SIO, and
test devices). The GPU register region sets it false: `machine_gpu_write`
performs the existing GPU/timer sync, calls `sync_gpu_irq`,
`interrupts_update_cpu`, and refreshes `cpu->irq_pending` when the live line
changes, then leaves `bus->immediate` clear. It still sets the boundary true
when the write changes `I_STAT` (for example GP0(1Fh) latching IRQ1) or when a
debug/trace hook is active.

Built-in handlers continue to use the immediate path exactly as before; the
JIT continuation skips the scheduler round trip only for the classified
non-immediate writes.

### D4. Slow-PC membership set

Replace `JitContext::slow_pcs[]` linear search with an arena-owned fixed-size
open-addressed `u32` table (or hash + linear overflow list from the existing
arena). Guest PCs are word-aligned, so store `pc | 1` with zero as empty, and
grow geometrically like spans/sites. `slow_pc_contains` becomes an average O(1)
probe; the cap and clear-on-map-change behavior stay. During compile, checking
membership remains a lookup, not an O(n) scan, so many faulting MMIO PCs do not
progressively slow down block compilation.

### D5. Alternatives considered

- **Mapping the whole 64 KiB scratchpad/I/O page read-write:** rejected because
  I/O bytes would bypass device handlers and alias register backing directly.
- **Mapping the 4 KiB scratchpad page read-write:** rejected because the valid
  1 KiB scratchpad shares that host page with the I/O block/tail; the tail
  would become readable and scratchpad loads would enter the RAM/BIOS data
  cost path. A 4 KiB host protection cannot express the 1 KiB boundary.
- **Checking the scratchpad range on every dynamic memory access:** rejected
  because it penalizes all ordinary RAM/BIOS loads and stores; the fault-driven
  stub pays the check only at call sites that ever touch the scratchpad.
- **Always returning to the scheduler after every slow access:** rejected; it
  was the previous behavior and prevents continuation/chaining after slow
  accesses.
- **Handling all device stores without scheduler boundaries:** rejected; DMA
  starts and CD/interrupt transitions can be observed immediately by the next
  instruction, so they keep the existing immediate path.

## Measured Result

Functional verification:
- `slopstation_test`: added coverage for KUSEG/KSEG0 scratchpad width loads and
  stores, tail/KSEG1 fault behavior, fastmem-off checked fallback, GPU GP1
  continuation, GPU GP0(1Fh) IRQ boundary, BIOS store continuation, load-delay
  and branch-delay-slot slow accesses, and 70 distinct slow-PC faults forcing
  hash-table growth; all pass.
- PeterLemon CPU manifest: 29/29 pass with `--jit on` and 29/29 with
  `--jit off`.
- `ctest --test-dir out/build/x64-windows -R slopstation`: 23/23 pass,
  including JaCzekanski CPU with and without JIT, PeterLemon CPU, GPU golden
  suite, and all SPU suites.

Benchmarks (host shared/variable; paired sequentially against the preserved
pre-change `out/bench-baseline/slopstation_bench.exe`):
- `--path all --cycles 8000000 --jit on`: JIT 235.7M -> 341.5M cycles/s,
  scheduled 58.0M -> 113.4M cycles/s, precise 14.6M -> 21.2M cycles/s
  (host runs vary up to ~2x; no ALU regression observed).
- `--path transfers`: checksum `80b40000` unchanged; direct GP0 upload
  ~222 Mwords/s, bulk upload ~9.2 Gwords/s, masked copy ~7.4 Gpx/s.
- `--path jit-gpu --cycles 8000000`: direct GP0 fill loop reaches
  ~11-16 Mwords/s (~2.18M words, 11.6M fill pixels) with VRAM `001F`,
  patched slow stubs active, and no per-word scheduler boundary.

## Risks / Trade-offs

- [Windows 4 KiB page granularity vs 1 KiB scratchpad] -> Keep the scratchpad
  in `Bus::scratch` and use a fault-driven direct stub with a runtime 1 KiB
  range check; the tail/I/O/KSEG1 remains guarded and the checked fallback is
  unchanged.
- [JIT continuation changes load-delay behavior] -> Reuse the existing
  `PendingLoad`/`load_mode` commits and reload the post-op register cache;
  differential tests cover load-loaded/overwritten/read-in-delay-slot cases
  across slow accesses and delay-slot exits.
- [Device ordering changes] -> Only the GPU region opts out of immediate
  boundaries, and its handler updates IRQ lines and `irq_pending`; IRQ-status
  changes and trace hooks still force the scheduler boundary. CPU/GPU/machine
  suites and direct-GP0 JIT tests gate this.
- [Scratchpad stub sees a different address later] -> The stub re-checks the
  guest VA and branches to the checked slow stub when invalid; tail/KSEG1
  faults match the interpreter.
- [Guest code in scratchpad] -> Scratchpad fetch remains rejected by
  `bus_fetch_is_cacheable`/`bus_fetch_slow`; no cached block can enter it.

## Migration Plan

Landed in independent commits: (1) scratchpad fault stub and bus/GPU handler
classification, (2) slow-PC set, (3) continuation stubs, (4) tests and
verification. Each step keeps the old fallback and can be reverted
independently.
