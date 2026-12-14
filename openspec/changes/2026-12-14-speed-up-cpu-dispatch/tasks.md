# Tasks

## 1. Profile the scheduler and dispatch tier

- [x] 1.1 Measure baseline scheduler shares with `slopstation_bench --path scheduled --stats` and full-machine `--path game --stats`; record block counts, block lengths, scheduler iterations, JIT entries, and precise steps
- [x] 1.2 Verify the ALU hot loop is a two-op self-branch and that the reported scheduler share includes `--stats` `rdtsc` overhead per block/step
- [x] 1.3 Save the pre-change `slopstation_bench.exe` for paired comparisons

## 2. Implement dispatch optimizations

- [x] 2.1 Add the machine-built watch-PC hash and use it in scheduled loops with a linear fallback for direct `CpuWatch` callers
- [x] 2.2 Add `Cpu::irq_pending`, refresh it on all SR/CAUSE-changing paths and run entry, and gate the per-block interrupt check on it
- [x] 2.3 Add `CachedBlock::chain_block` successor prediction with PC/generation/count/trace validation, reordered into existing struct padding (size unchanged)
- [x] 2.4 Extract `block_run_ops` from `cpu_run_block` and add the resident-state `cpu_run_chained` loop for JIT-off, unprofiled, non-paranoid runs

## 3. Verification and evidence

- [x] 3.1 Run `ctest --test-dir out/build/x64-windows -R slopstation` (17/17), the PeterLemon manifest (29/29), the GPU manifest (19/19), and the base suite (ok)
- [x] 3.2 Run paired `tools/bench_interpreter_pairs.py --path all` (5 pairs, 1.562x), `--path scheduled` (1.594x), `--path nocache` (1.115x), and `--path jit` (1.005x)
- [x] 3.3 Run paired Crash 900-field JIT-off (1.234x; noisy rerun 1.170x), Crash 1,500-field JIT-on (1.046x median), and SotN 400-field JIT-off (1.045x median) comparisons
- [x] 3.4 Verify byte-identical PPM output and exact cycle totals against baseline for Crash (JIT on, JIT off, trace) and SotN (JIT off)
- [x] 3.5 Verify `git diff --check` and clean MSVC build

## Workflow follow-up

- Change archived as an internal optimization (`skip_specs: true`); no
  guest-visible behavior change. No 10x dispatch change exists; measured wins
  are recorded in `design.md`.
