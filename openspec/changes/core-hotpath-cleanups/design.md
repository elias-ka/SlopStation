# Design

## Context

See `proposal.md` - Why. These changes target the scheduled block interpreter,
bus mapping updates, and JIT bookkeeping while keeping the precise path and
all architectural semantics unchanged.

## Decisions

### D1 - BlockState fast memory ops

`block_run_fast_mem` handles aligned Lb/Lbu/Lh/Lhu/Lw/Sb/Sh/Sw only when
`SR.ISC == 0` and the relevant fast page entry is non-null. It reproduces the
existing bookkeeping exactly: update `pc`/`next_pc`, move the pending load to
`previous_load`, queue a load and apply `load_mode` (immediate/delayed/cancel),
charge fetch cycles plus data-page cycles minus one for loads, and mark
`bus->fault = false`. Any other case returns false before mutating state so the
caller takes the existing `step_cached_op` path (exceptions, device side
effects, isolated cache, misalignment, LWL/LWR/SWL/SWR).

### D2 - Incremental bus mirrors

Cacheable RAM and BIOS mappings are disjoint page ranges. Helper functions
update only the maximum RAM mirror pages (16 MiB / 64 KiB x 3 segments) or BIOS
pages (4 MiB / 64 KiB x 3 segments), clearing entries outside the active span
and setting cost entries alongside pointers. `bus_rebuild_pages` remains for
init/reset full clears. `bus_register` still adds the region to the slow-path
region list and overlap check but no longer touches the page tables or
generations because region lookup reads that list dynamically.

### D3 - Single fetch resolution

`cpu_step` computes the fetch page pointer once. Fast pages derive fetch cost
from cacheability and `page_cycles`; the same pointer supplies the instruction
word after the interrupt and alignment checks. Slow pages use the existing bus
helpers. `check_interrupt` checks SR.IEC first and only then loads CAUSE,
preserving the existing direct-cop0 host-test behavior without relying on the
cached `irq_pending` flag.

### D4 - Dynamic JIT registries

`JitContext` stores arena pointers, capacities, and counts for spans, sites,
and slow PCs. Growth doubles from 256/1024/64 up to the existing packed-index
caps, copying live entries. The asmjit allocator continues to pool executable
blocks internally; the registry arrays are no longer fixed 3.3 MiB per machine.

### D5 - Shared GTE register table and cold executor

`gte_data_access` (0..31) and `gte_control_access` (32..63) return descriptors
carrying offset, width, sign extension, and special read/write kind. The
interpreter accessors use them directly; the JIT emitter looks up the same
descriptors at compile time and emits the matching load/store or special-case
sequence. Special registers (SXY FIFO, IRGB/ORGB, LZCS/LZCR, FLAG) keep their
named behavior in both consumers. The redundant cached-op executor was removed;
cold block ops re-run the decoded instruction through `execute`, matching
single-step semantics.
