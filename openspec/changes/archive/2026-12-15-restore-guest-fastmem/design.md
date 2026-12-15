# Design

## Context

See `proposal.md` - Why. The `GuestWindow` platform layer already provides a
per-machine placeholder reservation, shared backing, view mapping, protection
changes, and teardown on Windows and POSIX. `77c81cc` changed the window layout
and the JIT/bus integration to a compact physical-offset layout; this design
restores the guest-VA layout and removes the software classification from the
JIT hot path.

Current constraints that shape the approach:

- `Bus` owns the window pointer, the guest-window base, the page-table fast
  path, and mapping/code generations (`src/emulator/bus.h`, `bus.cpp`).
- The JIT already has a block prologue that installs a base register (`r12`),
  a dual-mapped writable alias for patch slots, callsite metadata, a process
  fault handler, and out-of-line checked slow stubs (`src/emulator/jit_x64.cpp`).
- COP0 `SR` writes and `RFE` already end a cached block in the block builder
  (`src/emulator/block_cache.cpp`), and the interpreter's `load_bus`/`store_bus`
  implement the isolated-cache path when `SR.IsC` is set (`src/emulator/cpu.cpp`).
- The core uses arena memory only; OS handles and mappings live in
  `GuestWindow` and are released by `machine_destroy`.

Hardware references: `ps1_docs/system/memorymap.md` (segments, regions,
aliases), `ps1_docs/system/memorycontrol.md` (DRAM_CTRL/DEV2 mirror windows and
cache-control), `ps1_docs/cpu/cpuspecifications.md` (fetch/data costs and
alignment exceptions), and
`ps1_docs/kernelbios/file-execute-and-flush-cache.md` (flush contract).

## Goals / Non-Goals

**Goals:**

- Restore a 4 GiB guest-virtual-address window indexed by guest VA, with RAM
  and BIOS mirrors mapped at KUSEG/KSEG0/KSEG1.
- Make dynamic JIT fastmem accesses a direct guest-VA host access with only an
  alignment check, patch slot, and cycle accounting.
- Remove per-access `SR.IsC` loads/tests and software segment/mirror/IO
  classification from the generated hot path.
- Keep checked-path semantics exact for values, effects, cycles, exceptions,
  load delay, and device boundaries.
- Keep the checked fallback for hosts without a usable window or fault handler.

**Non-Goals:**

- Self-modifying-code page-protection invalidation.
- Resuming a slow/faulting access mid-block with a trampoline.
- Direct fastmem for scratchpad or I/O.
- Changing guest-visible memory map, mirror, or timing behavior.
- Non-x86-64 JIT backends or a macOS fault handler.

## Decisions

### D1 - 4 GiB guest-VA window layout and backing

Reserve `4 GiB` per machine (the full 32-bit guest virtual address space) and
map the maximum RAM/BIOS mirror spans as views of one shared backing object:

```text
0x00000000  KUSEG RAM mirrors (RW, up to 16 MiB)      mapped
0x1F800000  scratchpad                                guard (unmapped)
0x1F801000  I/O, DEV8, EXP1/EXP3, cache-control       guard (unmapped)
0x1FC00000  KUSEG BIOS mirrors (RO, up to 4 MiB)      mapped
0x20000000  KUSEG hole                                guard (unmapped)
0x80000000  KSEG0 RAM/BIOS mirrors                    mapped
0xA0000000  KSEG1 RAM/BIOS mirrors                    mapped
0xC0000000  KSEG2                                     guard (unmapped)
```

- Backing is `BUS_RAM_SIZE + BUS_BIOS_SIZE` (2.5 MiB): RAM views map backing
  offsets modulo `BUS_RAM_SIZE`; BIOS views map the 512 KiB BIOS image.
- RAM aliases are `0x00000000`, `0x80000000`, `0xA0000000`, each with
  sixteen 1 MiB views covering `BUS_RAM_MIRROR_MAX`. BIOS aliases are
  `0x1FC00000`, `0x9FC00000`, `0xBFC00000`, each with eight 512 KiB views
  covering `BUS_BIOS_MIRROR_END - BUS_BIOS_BASE`. That is 72 maps/views
  (48 RAM + 24 BIOS), within the existing 96-entry arrays.
- `machine_create` sets `bus.ram = window->base` (KUSEG RAM is at offset 0) and
  `bus.bios = window->base + BUS_BIOS_BASE` (KUSEG BIOS). The scratchpad stays
  in the persistent arena (`bus->scratch`) and is deliberately not mapped.
- `bus_sync_window` updates protections for every alias base: RAM spans below
  `ram_mirror_size` are `ReadWrite`, inactive mirror spans are `None`; BIOS
  spans below `bios_span` are `Read` (writes fault), inactive spans are `None`.
  It uses the same 1 MiB / 512 KiB granularity as the mapped views.
- `bus_can_fastmem` validates width/alignment and checks the guest-VA window
  contains `addr` with the requested access. Because the window maps only RAM
  and read-only BIOS, scratchpad/I/O/hole/KSEG2/BIOS writes are rejected or
  fault naturally.

Alternatives considered: keeping the compact 36 MiB layout (reintroduces
per-access segment/mirror software classification and baked mirror spans,
the regression this change removes); a software pointer-table LUT (still adds
a table load and shift per access, and the target 64-bit hosts support a 4 GiB
placeholder reservation); mapping the scratchpad (the valid 1 KiB and invalid
3 KiB tail share a 4 KiB host page, and its one-cycle cost differs from RAM).

Memory layout and lifetimes: `GuestWindow` is arena-allocated from the
persistent arena; its reservation, section/memfd handle, and views are OS
resources released by `guest_window_destroy` from `machine_destroy`. No new
heap allocation or persistent format is introduced.

### D2 - Direct JIT fastmem emission

`r12` remains the window base (`bus->fastmem_base`) when the window is active,
or `bus->ram` in the no-window fallback. Generated guest addresses stay
zero-extended 32-bit values and index `[r12 + rdx]` directly:

1. Load the guest base register into `edx` and add the signed immediate
   (32-bit wraparound matching the MIPS effective address).
2. For width > 1, test the low address bits and branch to the checked slow
   stub on misalignment. This check is required because x86 does not fault on
   unaligned loads and PS1 requires `AdEL`/`AdES`
   (`ps1_docs/cpu/cpuspecifications.md`).
3. Execute the five-byte patch slot, then the direct host load/store through
   the window. The slot remains inert NOPs on the hot path and the fault
   handler patches it to the out-of-line checked stub through the dual-mapped
   writable alias; keeping the fixed slot avoids variable-length instruction
   rewriting in the handler.
4. For loads, charge the data cost after the load: `test edx, 1F000000h`
   distinguishes mapped RAM (physical bits 28..24 clear) from mapped BIOS
   (physical bits 28..24 set), with a runtime `bios_cycles` read on the BIOS
   branch and `+6` cycles on the RAM path (fetch is already charged; total RAM
   data cost is 7, `ps1_docs/cpu/cpuspecifications.md`). Stores use the
   existing fetch-only cost.
5. Commit the loaded value through the existing load-mode/pending-load path.

Removed from the dynamic fastmem path: `SR.IsC` loads/tests, segment extraction
and comparisons, KUSEG bounds, address masking, RAM mirror size comparison,
BIOS/IO translation, and the post-load range comparison. Static zero-base
addresses keep compile-time `bus_can_fastmem` specialization: a mapped direct
address skips the patch slot and alignment test and uses its compile-time
RAM/BIOS cost; a compile-time non-direct address emits the checked slow call
directly. Blocks with `slow_pc` marked or a missing fault handler emit the
checked slow call directly rather than re-emitting the software classification
chain. The no-window fallback retains its existing
software RAM fast path (minus the per-access ISC check, covered by D3).

Alternatives considered: relying on the x86 alignment fault for misaligned
accesses (not possible: unaligned loads do not fault); patching the access
instruction itself instead of a NOP slot (variable instruction length and
metadata complexity; the slot cost is small compared with the removed checks);
charging a constant data cost for RAM and BIOS (would break cycle equivalence).

### D3 - Hoist `SR.IsC` handling to the runner and block boundaries

Isolated cache mode changes memory semantics to i-cache storage access and
must not use direct host memory accesses. Because `SR` writes and `RFE` end a
cached block, the scheduled runner is the correct state boundary:

- In `cpu_run_until`, the branch that selects the single-step path includes
  `(cpu->cop0[COP0_SR] & SR_ISC) != 0` (alongside delay-slot, non-linear, and
  non-cacheable-fetch checks). While isolated mode is set, execution uses the
  checked single-step path, which implements the isolated i-cache model.
- Blocks that can write COP0 `SR` (including `RFE`) are marked at block build
  time and force a return to the runner at block end instead of chaining into
  a successor. Thus a transition into or out of isolated mode is observed
  before the next compiled block or chained successor can execute.
- Remove all per-access `cop0[SR]` loads/tests from both the window fastmem and
  no-window software JIT paths. Normal cached-mode blocks no longer touch
  `SR` per memory access.

Alternatives considered: switching the base register to an unmapped guard
address when isolated (turns every isolated access into a host fault storm);
keeping a per-access test (the current cost we are removing); compiling a
second isolated-mode block variant (more code and metadata for a rare mode).

### D4 - Fault patching, slow-PC fallback, and generations

The existing process fault handler and callsite table remain:

- A fault address inside the 4 GiB window is matched by host PC to the
  recorded access callsite; the handler patches the slot to `jmp rel32` to the
  out-of-line checked stub, marks the guest PC in `slow_pcs`, and resumes at
  the slot. The stub performs the checked bus access once, applies/commits the
  load according to the recorded load mode, raises guest exceptions on
  `bus->fault`, honors `bus->immediate` on device stores, and exits the block
  as required.
- The window is 4 GiB (`t_fault.size = window->size`), so I/O, expansion
  regions, scratchpad, KUSEG hole, KSEG2, BIOS writes, and inactive mirror or
  BIOS spans all fault inside the tracked window and are recovered by the
  existing path.
- Mapping generations keep their existing behavior: a pure flush may retain a
  revalidated block and its patched callsites; a mapping change discards
  compiled code and clears `slow_pcs`. Marked slow PCs or a missing fault
  handler emit the checked slow path directly.
- Misaligned accesses still branch to the checked slow path before any host
  access, so they raise the documented address exception rather than relying
  on the host fault handler.

Alternatives considered: removing `slow_pc` marking entirely and allowing one
fault per recompile (could cause fault storms on flush-heavy code); mid-block
slow resume (out of scope for this change, and the current spec's slow-access
behavior leaves the block).

### D5 - Timing, accuracy, and unresolved assumptions

No guest-visible cycle or exception semantics change. RAM and BIOS data costs
use the documented values; scratchpad cost and range errors come from the
checked path; stores retain fetch-only cost; load-delay and pending-load rules
are unchanged. 32-bit wraparound in guest effective-address calculation is
preserved by 32-bit `edx` arithmetic and zero-extension before indexing the
window.

No new hardware behavior is introduced. Isolated i-cache timing remains the
existing checked model (not cycle-exact refill modeling, unchanged from before
this change). `ps1_docs/system/memorymap.md`,
`ps1_docs/system/memorycontrol.md`, and
`ps1_docs/cpu/cpuspecifications.md` remain the reference for mappings, mirror
ranges, and costs.

## Risks / Trade-offs

- [A guest PC that alternates RAM and slow addresses loses fastmem for that
  instruction after a fault] -> Keep the existing slow-PC convergence rule;
  correctness is unchanged, and per-fault-type/per-callsite refinement can be
  added separately if measurement shows it matters.
- [First access to scratchpad/I/O/guard incurs a host fault] -> Patch-and-retry
  converges per callsite; marked slow PCs compile directly to the checked stub
  on recompile.
- [4 GiB reservation pressure across tests/machines] -> Existing
  `machine_destroy` teardown releases every fragment; hosts that cannot reserve
  the window keep the checked fallback.
- [Removing ISC checks could let a compiled path run in isolated mode] -> Runner
  gate blocks JIT entry while `SR.IsC` is set, SR-writing/RFE blocks cannot
  chain, and differential/ISC tests cover transitions in both directions.
- [Mirror protection changes and LUT can diverge] -> `bus_sync_window` updates
  all aliases at map-view granularity; add tests for RAM mirror shrink/expand,
  BIOS mirror toggle, and window/bus coherence.
- [Cycle-cost branch could be wrong for aliases] -> `1F000000h` bit test uses
  physical bits 28..24, unaffected by KSEG segment bits 31..29; add tests for
  RAM/BIOS loads through all three aliases and KUSEG/KSEG1 costs.
- [Fault handler range uses 64-bit window size] -> Use the existing 64-bit
  pointer/length fields (`iz`), not a 32-bit truncation; test faults at the
  window edges and on both platform handlers where available.

## Migration Plan

1. Restore the guest-VA window layout and bus surface from the pre-`77c81cc`
   design, removing scratchpad mapping and compact offsets.
2. Update and add window/bus tests for guest-VA layout, aliases, guards, mirror
   protections, and coherence.
3. Simplify JIT fastmem emission and slow-PC fallback; add ISC runner/block
   boundary handling.
4. Run differential, CPU, GPU, SPU, and game suites with fastmem on and off;
   measure fastmem on/off on the documented benchmarks and record the result.
5. Rollback: `--fastmem off`, `SLOPSTATION_BUILD_FASTMEM=OFF`, or reverting the
   change returns the JIT to the checked/software path with no guest-state or
   state-format migration.
