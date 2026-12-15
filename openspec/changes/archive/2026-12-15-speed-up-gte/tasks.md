# Tasks

## 1. Core GTE arithmetic

- [x] 1.1 Add constexpr flag/range constants and fast in-range MAC/IR/clamp/SXY helpers
- [x] 1.2 Pack color FIFO writes and remove redundant primary-color MAC checks
- [x] 1.3 Add bounded RTPS scalar fast path
- [x] 1.4 Add SSE2 bounded RTPT fast path with exact scalar fallback

## 2. JIT COP2 execution

- [x] 2.1 Inline MFC2/CFC2/MTC2/CTC2 register moves with CU2 cold exits
- [x] 2.2 Inline GTE commands with direct `gte_execute` calls and constant latency
- [x] 2.3 Inline LWC2/SWC2 memory transfers through direct-memory/fault-patch paths

## 3. Verification and evidence

- [x] 3.1 Add `--path gte` microbenchmark and paired comparison script
- [x] 3.2 Verify randomized old-vs-new differential fuzz has 0 mismatches
- [x] 3.3 Verify `gte-test-all` precise + JIT and full ctest 22/22
- [x] 3.4 Record paired command/JIT measurements in design.md and archive change
