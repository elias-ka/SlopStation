# Design

## Block eligibility

`code_cache_build` sets `BLOCK_FLAG_SPIN` after decoding when:

- the block is not low-RAM, has no trace side exits, and ends with a branch and
  delay slot (`slot_index == count - 1`);
- the branch is `Beq`, `Bne`, `Blez`, `Bgtz`, or `J`, with target equal to
  `block->pc`;
- ops before the branch are local ALU ops from a pure allowlist or aligned
  loads (`Lb`/`Lbu`/`Lh`/`Lhu`/`Lw`); no stores, coprocessor/GTE ops,
  multiply/divide, exceptions, or calls;
- no load base register is written by an earlier op in the block, so each
  load's effective address is its entry-time base register plus the decoded
  immediate;
- the delay-slot op is a local non-control ALU/Nop op;
- local ops only write load-destination registers (so timeout counters and
  countdown delay loops that change every iteration are not candidates);
- a conditional loop must contain at least one load.

## Pure read predicate

`bus_spin_read_pure(bus, addr, width)` returns true for mapped RAM/BIOS pages
and valid scratchpad reads, plus width-aligned reads of registers with no
read side effects that only change at scheduler deadlines:

- I_STAT/I_MASK `1F801070h`/`1F801074h` (width 4)
- DMA registers `1F801080h..1F8010FFh` (width 4)
- CD-ROM status/control bytes `1F801800h`/`1F801803h` (width 1)
- SPU status `1F801DAEh` (width 2)

Side-effecting reads (GPUREAD, CD result/data FIFOs, SIO data, timer counters)
and writes are rejected. GPUSTAT (`1F801814h`) is also rejected: its bit 31
tracks the scanline and can change without a scheduled hblank deadline when
the GPU coalesces its next wake to VBlank. Hardware references:
`ps1_docs/system/iomap.md`, `ps1_docs/system/interrupts.md`,
`ps1_docs/system/dma.md`, `ps1_docs/cdr/cdromdrive.md`,
`ps1_docs/spu/soundprocessingunitspu.md`, `ps1_docs/gpu/status-register.md`.

## Fixed-point detection and cycle accounting

At candidate block entry, snapshot PendingLoad fields and CPU general
registers/HI/LO. After a normal block end whose PC returns to `block->pc`, if
the post-state equals the snapshot and the iteration cost is non-zero, skip
`(deadline - cycles_total) / iteration_cycles` extra whole iterations by adding
that many cycle costs. Floor division leaves the final partial iteration to
execute normally, preserving the exact number of cycles accumulated when a
deadline is reached. Any exception, device-immediate exit, changed state, or
impure load address disables the skip for that iteration.

## JIT coordination

The shared chain dispatch checks `BLOCK_FLAG_SPIN` before selecting a successor
and jumps to its cold-return path, which publishes full pc/next_pc/current_pc
state and returns to `cpu_run_prepared`. That runner then performs the same
snapshot/fixed-point check and fast-forward for JIT and non-JIT paths.
Backward compatibility: wait-loop candidates are rare; other blocks keep the
existing chained fast path.

## Risks

- Skipping a loop that reads a time-varying register would overshoot a wait;
  avoided by the strict pure-read address allowlist and excluding timer
  counters.
- State comparison must ignore cycle counters and transient bookkeeping; only
  architectural registers, HI/LO, and pending loads are compared.
- Watch PCs are already excluded from block contents by the builder, so
  skipping cannot bypass an observation PC inside the loop.
