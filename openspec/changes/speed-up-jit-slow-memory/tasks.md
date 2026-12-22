# Tasks

## 1. Scratchpad fast path

- [x] 1.1 Add a fault-driven scratchpad direct stub for the valid 1 KiB KUSEG/KSEG0 ranges using `Bus::scratch`, with KSEG1/tail/I/O still routed to the checked path and checked fallback when fastmem is off
- [x] 1.2 Keep `Bus::scratch` arena-backed, preserve instruction-fetch rejection, and verify `slopstation_test_cpu` / `slopstation_test_peterlemon` remain green
- [x] 1.3 Add bus/JIT tests reading and writing both scratchpad aliases across widths, checking tail/KSEG1/I/O isolation, and verifying the fastmem-disabled checked fallback

## 2. Slow-PC set

- [x] 2.1 Replace `JitContext::slow_pcs` linear scans with an arena-owned open-addressed set and verify map-change clear and capacity bounds
- [x] 2.2 Add a test compiling 70 distinct slow I/O PCs to force table growth, verify slow-PC suppression after rebuild, and run paired `slopstation_bench --path all` for no regression

## 3. Slow-access continuation stubs

- [x] 3.1 Extend slow-access helper status (`JitStepResult`) to distinguish continue, immediate scheduler boundary, and exception; verify `slopstation_test_cpu --jit on`
- [x] 3.2 Emit continuation resume/block-tail paths so completed slow loads/stores preserve caches, `PendingLoad` modes, `pc`/`next_pc`, delay-slot flags, and cycle totals
- [x] 3.3 Add differential JIT-vs-interpreter tests for scratchpad, MMIO reads/stores, load delays, branch delay-slot slow loads, GPU stores, BIOS stores, and faulting addresses

## 4. Device-store immediacy classification

- [x] 4.1 Add per-region immediate-write policy (default true) and gate GPU writes through it while preserving true boundaries for other devices and trace/debug hooks
- [x] 4.2 Update GPU writes to sync latched IRQ state/CPU line and refresh `irq_pending`, setting immediate on IRQ status change; verify GPU interrupt tests and golden GPU suite `slopstation_test_gpu --manifest roms/tests/gpu_tests.txt`
- [x] 4.3 Add `slopstation_bench --path jit-gpu` direct-GP0 fill workload verifying VRAM output and that patched JIT direct writes continue without per-word scheduler boundaries

## 5. Verification and evidence

- [x] 5.1 Build and run `cmake --build --preset x64-windows-rel`, `ctest --test-dir out/build/x64-windows -R slopstation`, and the PeterLemon CPU manifest with JIT on/off
- [x] 5.2 Record paired benchmark results for scratchpad/MMIO/direct-GP0 workloads and verify no regression on the existing ALU and GPU transfer benchmarks
- [x] 5.3 Update scratchpad comments/references and record measured results in `design.md`

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
