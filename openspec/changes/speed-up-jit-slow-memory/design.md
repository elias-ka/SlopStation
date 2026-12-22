# Design

## Context

See `proposal.md` - Why. The guest window currently maps RAM aliases and BIOS
aliases only (`machine_map_guest_window` in `src/emulator/machine.cpp`), leaving
scratchpad, I/O, and KSEG2 unmapped. `guest_window.h` maps views at 4 KiB page
granularity but Windows placeholder replacement requires a 64 KiB allocation
granularity view; you can still `VirtualProtect` individual 4 KiB pages inside
a mapped view. `Bus::read_page`/`write_page` are 64 KiB LUTs used by the checked
path, and the fastmem JIT emits direct `[r12 + guest_va]` accesses with a
fault-handler patch slot. The checked bus rejects scratchpad instruction fetch
(`bus_fetch_slow`) and handles `SR.IsC` isolated accesses before any window
lookup.

`JitEmitState` currently emits a slow access stub only as a block-exit path:
`emit_slow_memory` restores `pc`/`next_pc`, flushes the register cache, calls
`cpu_jit_step_op`, and jumps to the shared return epilogue. The fault handler
patches the slot to that stub and calls `slow_pc_mark`, whose lookup is a linear
scan of up to 4096 PCs.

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

### D1. Scratchpad views with sub-page guard protection

Use a dedicated 64 KiB scratchpad backing region inside the window's shared
backing file, or an equivalent per-machine mapping. Map a 64 KiB view at guest
`0x1F800000` and at `0x9F800000`, both backed by the same physical bytes, so
the KUSEG and KSEG0 aliases observe one scratchpad. Then protect:

- `guest + 0x0000..0x0FFF` as `ReadWrite` (the 1 KiB scratchpad and padding),
- `guest + 0x1000..0xFFFF` as `None` so the shared I/O page and expansion
  holes fault into the checked path.

Do not map `0xBF800000`: hardware rejects KSEG1 scratchpad data accesses
(`ps1_docs/system/memorymap.md`) and `bus_read_slow`/`bus_write_slow` already
enforce that distinction. Point `Machine::scratch`/`Bus::scratch` at the mapped
backing when the view is available; if mapping or protection fails, destroy the
failed view and keep the arena scratch buffer and checked path. `GuestWindow`
view bookkeeping (`guest_window_set_access`) must record the 4 KiB read-write
interval and the non-accessible remainder; `guest_window_contains` is used only
by compile-time static-address checks, not by the runtime fault path.

The bus fastmem predicate should accept scratchpad only for data reads/writes
with width 1/2/4 and alignment checked as today; instruction fetches remain
non-cacheable and rejected by `bus_fetch_is_cacheable`.

### D2. Slow-memory continuation stubs

Extend each emitted memory op to have a continuation label after the access.
The out-of-line slow stub captures the register-cache snapshot and operation
metadata as today, calls a new helper entry (or an extended
`cpu_jit_step_op`) that:

- performs the checked access and returns a packed status:
  - exception raised (exit block),
  - immediate scheduler boundary (exit block after publishing state),
  - completed with value/commit needed (resume),
- commits a loaded value using the normal load-mode rules (`IMMEDIATE`,
  `DELAYED`, `CANCEL`), restores cached register invariants, and returns to
  the continuation label.

Because helper calls require spilling dirty host-cached guest registers before
the call, the stub must spill into `Cpu::gpr[]` before calling and restore the
cache mapping expected at the continuation. For a slow load/store in the middle
of a block, emit a continuation that reloads only the registers needed by later
ops; the simplest safe implementation clears the cache at the continuation and
continues from Cpu state. The block-exit path remains for exceptions, device
stores that set `bus->immediate`, delay-slot side exits, watch stops, and
control-flow exits. Existing fault-patched forward access slots keep their
first-fault behavior and then use the same continuation stub on later executions.

State that must be preserved at a continuation: `cpu->current_pc`,
`pc`/`next_pc`, `pending_load`/`previous_load`, `written_mask`,
`delay_next`/`in_delay_slot`, cycle total, and any pending stall. The helper must
be called with the JIT frame's `JIT_CYCLES_REG` synchronized to
`Cpu::cycles_total`, then reloaded after the call, matching `emit_helper_call`.
Direct register-cache commits must respect `BLOCK_LOAD_DELAYED` and
`BLOCK_LOAD_CANCEL` as well as `pending_load.valid` from a preceding op.

### D3. Device-store immediacy classification

The bus write path currently sets `bus->immediate = true` for every region
write. Add a per-region or per-handler predicate `needs_immediate`/return value
so a write can report whether the scheduler must run before the next guest
instruction. Keep it true for DMA channel starts, CD-ROM command/control
queues, timer mode/counter writes that can affect pending timer events, and any
write where the device may raise/clear an IRQ line that the next instruction can
observe through the interrupt controller. For GPU GP0/GP1 writes, call the
existing GPU/timer sync and `sync_gpu_irq` (or mark the interrupt dirty and update
the CPU line) inside the handler, then allow the block to continue. Tracing
hooks must still observe the write in the same order and keep the current
non-continuation behavior when a debug or trace hook is active.

`machine_service_immediate` remains the authority for the true immediate cases;
the JIT continuation simply skips the scheduler round trip for the classified
non-immediate writes. This classification is based on device behavior in
`ps1_docs/system/interrupts.md`, `ps1_docs/system/dmachannels.md`,
`ps1_docs/gpu/status-register.md`, and `ps1_docs/cdrom/…`.

### D4. Slow-PC membership set

Replace `JitContext::slow_pcs[]` linear search with an arena-owned fixed-size
open-addressed `u32` table (or hash + linear overflow list from the existing
arena). Guest PCs are word-aligned, so store `pc | 1` with zero as empty, and
grow geometrically like spans/sites. `slow_pc_contains` becomes an average O(1)
probe; the cap and clear-on-map-change behavior stay. During compile, checking
membership remains a lookup, not an O(n) scan, so many slow MMIO/scratchpad PCs
do not progressively slow down block compilation.

### D5. Alternatives considered

- **Mapping the whole 64 KiB scratchpad/I/O page read-write:** rejected because
  I/O bytes would bypass device handlers and would alias register backing
  directly; guard protection is required.
- **Special-casing scratchpad only in the JIT emitter with a branch per data
  access:** rejected as a first choice because it adds a range check to every
  memory op; a protected shared view removes that cost for all data accesses.
- **Always returning to the scheduler after every slow access:** rejected; it is
  the current cost and prevents chaining on scratchpad-heavy code.
- **Handling all device stores without scheduler boundaries:** rejected; DMA
  starts and CD/interrupt transitions can be observed immediately by the next
  instruction, so they keep the existing immediate path.

## Risks / Trade-offs

- [Windows 64 KiB view granularity vs 4 KiB scratchpad protection] -> Map the
  64 KiB view containing the scratchpad and use 4 KiB `VirtualProtect` ranges;
  verify guard faults route to the checked path and destruction restores
  placeholders. If any step fails, fall back to the current arena scratchpad.
- [JIT continuation changes load-delay behavior] -> Reuse the existing
  `PendingLoad`/`load_mode` commits and add differential tests for
  load-loaded/overwritten/read-in-delay-slot cases across slow accesses.
- [Device ordering changes] -> Only classify proven non-immediate writes; keep
  trace/debug hooks on the old path; run CPU/GPU/machine test suites and
  scratchpad/MMIO differential workloads.
- [Protected scratchpad page faults under JIT] -> Fault handler patches the
  access to the continuation stub, not permanently to a block-exit path; verify
  repeated accesses resume without re-faulting every time.
- [Guest code in scratchpad] -> Scratchpad fetch remains rejected by
  `bus_fetch_is_cacheable`/`bus_fetch_slow`; no cached block can enter it.

## Migration Plan

Land in independent commits: (1) scratchpad mapping and bus predicate, (2)
slow-PC set, (3) continuation stubs, (4) device-store classification. Each step
keeps the old fallback available and can be reverted independently.
