# Tasks

## 1. Baseline and differential JIT coverage

- [x] 1.1 Record baseline `slopstation_bench --path all` and JIT-heavy game/profile rates and add a synthetic workload covering calls/returns, unaligned accesses, overflow arithmetic, multiply/divide, and COP0
- [x] 1.2 Ensure a differential JIT-vs-interpreter harness can compare registers, HI/LO, pc/next_pc, pending loads, exception state, and cycles for targeted workloads

## 2. Inline arithmetic and multiply/divide

- [x] 2.1 Emit inline `Add`/`Sub`/`Addi` with native overflow checks and cold exception exits; verify PeterLemon `ADD/ADDI/SUB` tests, JaCzekanski CPU JIT tests, and random overflow/delay-slot differentials
- [ ] 2.2 Emit inline `Mult`/`Multu`/`Div`/`Divu` with exact HI/LO results, divide edge cases, and `muldiv_ready` latency; verify all thresholds, negative values, divide-by-zero, and `0x80000000/-1` against the helper/reference
- [ ] 2.3 Emit inline `Cop0` data moves/RFE where block rules allow, preserving SR/CAUSE writable bits, PRID constant behavior, `irq_pending`, and block-end mode changes; verify CPU/COP0 test suites

## 3. Inline unaligned memory operations

- [ ] 3.1 Add fastmem inline emission for `Lwl`/`Lwr`/`Swl`/`Swr` with exact merge formulas, load-mode commits, fault patching, and helper fallback for isolated/slow/faulting cases
- [ ] 3.2 Differential-test all byte alignments, sign/merge combinations, load-delay/cancel successors, and crossing-page faults against the interpreter; run `slopstation_test_cpu` with `--jit on` and `--jit off`

## 4. Successor prediction and low-RAM chaining

- [ ] 4.1 Add a second successor cache and a shared return-address stack with existing pc/liveness/generation validation; benchmark alternating call sites and verify differential JIT runs cover returns, jumps, map changes, and stale targets
- [ ] 4.2 Implement adaptive low-RAM write tracking using protected low-RAM views where available, with dirty fallback to existing word-comparison revalidation; verify stable kernel helpers chain and actively written low RAM remains correct under `slopstation_test_cpu --jit on`
- [ ] 4.3 Add a generated chain benchmark workload for low-RAM calls and verify no false execution from stale low-RAM code after a write

## 5. Invalidation list and deferred block-end state

- [ ] 5.1 Add the arena-owned compiled-block list and iterate only compiled blocks on code-generation changes; verify selective retention/recompile behavior with a FlushCache workload and existing JIT tests
- [ ] 5.2 Measure block-end pc/delay serialization; if material, defer publication to cold exits/returns while keeping all helper/watch/exception paths synchronized, then run the full differential and CPU/GPU suites
- [ ] 5.3 Reject or document any deferred-publication variant that regresses or weakens invariants

## 6. Verification and evidence

- [ ] 6.1 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation`, the PeterLemon manifest, and JaCzekanski CPU tests with `--jit on`
- [ ] 6.2 Record paired ALU/game/chain benchmark results and JIT compile/patch counts; verify no regression on interpreter or no-JIT paths
- [ ] 6.3 Record measured results and any rejected variants in `design.md`

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
