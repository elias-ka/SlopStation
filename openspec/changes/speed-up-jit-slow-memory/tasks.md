# Tasks

## 1. Scratchpad fastmem mapping

- [ ] 1.1 Extend `GuestWindow` mapping support to map the 1 KiB scratchpad at `0x1F800000` and `0x9F800000` with a shared backing page and 4 KiB guard protection for the rest of the 64 KiB page, verifying the checked path remains the fallback when mapping fails
- [ ] 1.2 Point `Bus::scratch`/`Machine` scratch storage at the mapped view when available, preserve the KSEG1 `0xBF800000` data rejection, and verify instruction fetch from scratchpad still faults with `slopstation_test_cpu` / `slopstation_test_peterlemon`
- [ ] 1.3 Add bus/JIT tests that read and write scratchpad through KUSEG and KSEG0 aliases, check that the first 4 KiB is isolated from the I/O page at `0x1F801000`, and verify the checked fallback when fastmem is disabled

## 2. Slow-PC set

- [ ] 2.1 Replace `JitContext::slow_pcs` linear scans with an arena-owned open-addressed set and verify the existing map-change clear and capacity bounds
- [ ] 2.2 Add a test or benchmark case that compiles a block with many distinct slow PCs and confirm compile time no longer grows quadratically (paired `slopstation_bench --path all` run)

## 3. Slow-access continuation stubs

- [ ] 3.1 Extend slow-access helper status to distinguish exception, immediate scheduler boundary, and completed access with load commit; verify the existing block-interpreter helper semantics remain unchanged via `slopstation_test_cpu --jit on`
- [ ] 3.2 Emit continuation labels and slow stubs that resume the current block after ordinary slow loads/stores, preserving caches, `PendingLoad` modes, `pc`/`next_pc`, delay-slot flags, and cycle totals
- [ ] 3.3 Add differential JIT-vs-interpreter tests covering scratchpad loads/stores, MMIO reads, unaligned accesses, load delays followed by slow accesses, and faulting addresses; verify identical state and cycles with `--jit on` and `--jit off`

## 4. Device-store immediacy classification

- [ ] 4.1 Add a bus/device write classification for immediate scheduler boundaries, keeping true for DMA starts, CD command/queue transitions, timer-affecting writes, and trace/debug-hook runs
- [ ] 4.2 Handle GPU GP0/GP1 writes without forcing a block exit by performing their GPU/timer sync and interrupt-line update in the handler; verify GPU interrupt/status tests and golden GPU suite `slopstation_test_gpu --manifest roms/tests/gpu_tests.txt`
- [ ] 4.3 Add a direct-GP0 workload to `slopstation_bench` (or an existing bench path) and verify JIT direct-write command sequences produce identical VRAM and no scheduler round trip per word

## 5. Verification and evidence

- [ ] 5.1 Build and run `cmake --build --preset x64-windows-rel`, `ctest --test-dir out/build/x64-windows -R slopstation`, and the PeterLemon CPU manifest with JIT on/off
- [ ] 5.2 Record paired benchmark results for scratchpad/MMIO-heavy workloads and verify no regression on the existing ALU and GPU transfer benchmarks
- [ ] 5.3 Update code comments/spec references that describe scratchpad as unmapped and record measured results in `design.md` after implementation

## Workflow follow-up

- Archive the change after review and verification; no guest-visible behavior change, `skip_specs: true`.
