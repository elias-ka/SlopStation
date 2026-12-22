# Tasks

## 1. Instrument and baseline

- [ ] 1.1 Record baseline headless `--path game` service counts and unprofiled paired wall time for BIOS-only and CPU-workload runs, plus `--stats`/`--profile` fractions
- [ ] 1.2 Add or extend a benchmark counter for scheduler entries per field and per-device deadline source, verifying the 120-field BIOS baseline reports ~748 services/field

## 2. Idle-SPU deadline batching

- [ ] 2.1 Add an SPU next-observable-event query and idle predicate derived from active/pending masks, IRQ enable, noise/CD sources, sweep, and transfer state; verify SPU register/audio tests still pass with cycle and host clocks
- [ ] 2.2 Extend idle `spu_step`/`machine_sync_spu` handling so silent cycle-clock output is advanced in batches without per-sample scheduler wakes while active voices retain exact sample visibility
- [ ] 2.3 Add tests for key-on/key-off, ENVX/ENDX/SPUSTAT reads, IRQ address reach, CD audio/XA, and transfer-busy state to verify no audible or observable change; verify WAV/audio hashes with `slopstation_test_spu`

## 3. Cached deadlines and dirty IRQ sync

- [ ] 3.1 Add per-device cached deadline state and dirty bits in `Machine`, mark dirty at every relevant device write/mode change, and compare cached versus full recomputation in a validation build over the test ROM suite
- [ ] 3.2 Replace unconditional IRQ-level sync calls in `machine_service_due` with dirty/event-gated sync and `interrupts_update_cpu` only on level change; verify timer/interrupt/machine tests and CD/SPU/SIO level tests
- [ ] 3.3 Add a debug/bench validation switch that recomputes all deadlines and IRQ syncs and asserts equivalence on a profile run; verify no divergent interrupt timing in the test ROMs

## 4. Run-session JIT setup

- [ ] 4.1 Split `cpu_run_until` into prepared and public wrapper entries, moving JIT bind/unbind/reclaim and `refresh_irq_pending` to `machine_run` session scope while preserving map/generation revalidation
- [ ] 4.2 Verify JIT CPU and GPU test suites (`slopstation_test_cpu --jit on`, `slopstation_test_gpu`, `slopstation_bench --path all`) report identical state/cycles and no regression on ALU JIT throughput

## 5. Verification and evidence

- [ ] 5.1 Build with `cmake --build --preset x64-windows-rel` and run `ctest --test-dir out/build/x64-windows -R slopstation`
- [ ] 5.2 Verify paired headless/game runs reduce scheduler service cost and wall time; record service counts and ratios in `design.md`
- [ ] 5.3 Verify active-SPU CPU load in a synthetic or game workload does not regress and host-clock audio remains unchanged

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
