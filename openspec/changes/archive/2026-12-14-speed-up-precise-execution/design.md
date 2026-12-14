# Design

## Context

Cached blocks previously excluded the first 64 KiB of RAM because the BIOS
kernel patches exception handlers and other low-RAM code without writing the
cache-control register. That region is not cold at runtime: a 1,000-field Crash
Bandicoot profile executed 16.3M cycles there, mostly at four hot handlers.

## Decisions

### D1 - Cache low RAM and revalidate words per entry

`bus_fetch_is_cacheable` now accepts the low RAM page. A `CachedBlock` records a
`low_ram` flag; `code_cache_lookup` compares `block->words` against
`bus->ram + (pc & 0xFFFF)` with `memcmp` on every low-RAM lookup. A mismatch
clears the block and rebuilds it, retiring any compiled span through the
existing build path. Blocks stop at the 64 KiB boundary during construction so
the comparison is contiguous and never crosses into normal RAM.

This preserves the guest-visible rule that normal RAM writes alone do not
invalidate, while low-RAM kernel patches become visible on the next block
entry. It avoids per-store tracking in the hot bus and JIT paths, which had
measurable overhead on store-heavy JIT code.

### D2 - Keep low RAM off the unvalidated JIT chain fast path

Generated chain code jumps directly between predicted successor blocks. Since a
low-RAM successor needs word validation, the fast path rejects blocks with
`low_ram != 0` and falls through to the C resolver, which runs
`code_cache_lookup` (including the word comparison) before returning a chain
entry.

### D3 - Fix block-entry exception state now that the vector is cacheable

`cpu_run_until` called `check_interrupt` at block entry without clearing the
previous block's `exception_taken` flag. With the low-RAM exception vector now
cacheable, a taken exception could loop forever on stale state. Clear the flag
and charge `bus_fetch_cycles` (plus any GTE command cycles) exactly as
`cpu_step` does.

### D4 - Guard idle device calls in `machine_step`

The precise `machine_step` calls every device once per instruction. Guard each
call with the same condition its early-out already used, inline the common GPU
accumulator and SPU sample-clock updates, and skip `interrupts_update_cpu` when
the computed line equals `cpu_line`. The device state transitions and exact
per-instruction cycle accounting are unchanged.

### D5 - Mix page bits into the block slot and raise the JIT hot threshold

Low-RAM PC offsets occupy the same low 16 address bits as normal RAM code, so
the old direct-mapped index caused hot low-RAM handlers to evict hot normal
blocks and trigger repeated recompilation. The slot index is now
`(pc * 0x9E3779B1) >> 18`, preserving direct-mapped lookup with one multiply
and shift while spreading page bits.

The JIT hot threshold rose from 4 to 64 executions. Compilation costs several
microseconds, so compiling one-shot and cold blocks dominated the scheduler
tier on games (3,072 compiles per 1,000 Crash fields) and on the ALU JIT path
(500 compiles for 20M cycles). Threshold 64 reduced those to ~1,592 and 25
respectively without losing hot-loop JIT coverage.

## Measurements

Host was shared with other agents during measurements, so paired process
CPU-time measurements were used where possible; wall times varied widely.

- ALU workload (`--path precise`, 20M cycles, 5 alternating pairs): median
  21.0M -> 31.4M cycles/s (**1.49x**); CPU time 1.00s -> 0.656s.
- ALU workload (`--path all`, 20M cycles, 5 pairs): total CPU time 1.203s ->
  0.906s (**1.33x**); precise 1.44x, scheduled 1.00x, JIT 1.10x.
- ALU workload (`--path jit`, 100M cycles, 5 pairs): median 523M -> 537M
  cycles/s (**1.03x**); `--path nocache` unaffected within host noise.
- Crash Bandicoot, 1,000 fields, 7 alternating pairs: median 1,024.8 ->
  1,123.4 fields/s (**1.10x** wall, **1.09x** cycle time). With stats, precise
  tier 16.3M cycles / 161 ms -> ~3.6k cycles / ~0.2 ms; final screenshot hash
  identical (`d7829d49...`).
- Symphony of the Night (disc-only shell workload), 600 fields, 5 pairs:
  median 1,387.6 -> 1,524.8 fields/s (**1.10x** wall, **1.095x** cycle time);
  precise tier 3.9M cycles / 49 ms -> 49k cycles / 0.8 ms.
- No 10x overall change was found. BIOS ROM is already cached and JIT-eligible.
