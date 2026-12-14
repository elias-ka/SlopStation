# Proposal

## Why

Full-machine stats showed the precise single-step tier accounting for a large
share of game execution time because the first 64 KiB of main RAM was never
cached. Crash Bandicoot spent 16.3M cycles (and about 17% of attributed time)
there over 1,000 fields; the same region holds kernel-patched exception
handlers and hot guest helpers. The precise ALU benchmark also spent more time
in `machine_step`'s per-instruction device fan-out than in the CPU itself.

## What Changes

- Cache blocks from the first 64 KiB of main RAM. Because the kernel patches
  low-RAM handlers without a guest cache flush, each low-RAM block compares its
  cached words against the RAM backing on every lookup and rebuilds (retiring
  any compiled span) when they differ. Low-RAM blocks stay off the JIT chain
  fast path so the resolver always performs that validation.
- Clear `Cpu::exception_taken` and charge the interrupted fetch at block entry
  now that the exception vector in low RAM can enter the cached path.
- Mix the 64 KiB page number into the block-cache slot index so low-RAM blocks
  do not evict normal RAM blocks at the same low 16 address bits.
- Raise the JIT hot threshold from 4 to 64 executions: compilation costs more
  than a few block-interpreter runs, and filtering cold blocks cut Crash
  compiles from 3,072 to ~1,592 (and the ALU JIT path from 500 to 25 compiles).
- Skip provably idle device work in `machine_step`: guard DMA pending/tick,
  MDEC, and CD-ROM steps on their active state, inline the common GPU
  accumulator update and SPU sample accumulation, and avoid the
  `interrupts_update_cpu` call when the interrupt line is unchanged.

No 10x overall change exists in this subsystem; BIOS was already cached and
JIT-eligible. These are the measured hot-path wins.

## Capabilities

### Modified Capabilities

- `emulator/block-execution`: low-RAM blocks are cached and revalidated on
  entry instead of being excluded.
- `emulator/jit-execution`: low-RAM blocks are JIT-eligible with per-entry
  word validation and never use the unvalidated chain fast path.

## Impact

- `src/emulator/bus.{h,cpp}`, `block_cache.{h,cpp}`, `cpu.cpp`, `jit_x64.cpp`:
  low-RAM caching and revalidation.
- `src/emulator/machine.cpp`, `cdrom.{h,cpp}`: precise-step idle guards.
- `src/tests/test_base.cpp`: low-RAM caching, patch, mirror, and JIT
  revalidation coverage.
- Device timings, cycle counts, and architectural state are unchanged.
