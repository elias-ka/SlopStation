# Tasks

## 1. Profile and baseline

- [x] 1.1 Measure `--path all`, `--path precise`, `--path scheduled`,
  `--path nocache`, and Crash Bandicoot `--path game --stats`.
- [x] 1.2 Confirm the precise tier on Crash is low-RAM execution (16.3M cycles,
  ~17% of attributed time) and BIOS ROM is already cached/JIT-eligible.

## 2. Low-RAM cached blocks

- [x] 2.1 Accept low-RAM fetch addresses in `bus_fetch_is_cacheable` and mark
  cached blocks with `low_ram`.
- [x] 2.2 Revalidate low-RAM cached words against the RAM backing on every
  lookup; rebuild and retire compiled spans on mismatch.
- [x] 2.3 Reject low-RAM successors in the JIT chain fast path.
- [x] 2.4 Clear `exception_taken` and charge interrupted-op fetch cycles at
  block entry.
- [x] 2.5 Add unit coverage for low-RAM caching, kernel-style patch without
  flush, mirror-alias patch, unrelated writes, and JIT revalidation.

## 3. Precise machine step and JIT warm-up

- [x] 3.1 Guard idle DMA, MDEC, and CD-ROM calls in `machine_step`.
- [x] 3.2 Inline the common GPU accumulator and SPU sample accumulation.
- [x] 3.3 Skip `interrupts_update_cpu` when the line is unchanged and inline
  the CD-ROM/SPU IRQ level checks.
- [x] 3.4 Mix page bits into the block-cache slot index and raise the JIT hot
  threshold from 4 to 64; update the hot-threshold/churn tests accordingly.

## 4. Verification

- [x] 4.1 Build all targets and run `slopstation_test` (passes).
- [x] 4.2 Run ctest suites and CPU/BIOS ROM manifests (ctest 17/17,
  PeterLemon, JaCzekanski CPU/GTE, amidog, SPU audio all pass).
- [x] 4.3 Run paired ALU (`all`/`precise`/`scheduled`/`jit`/`nocache`) and
  Crash/SotN game benchmarks; record medians.
- [x] 4.4 Confirm identical game screenshot and clean working tree.
