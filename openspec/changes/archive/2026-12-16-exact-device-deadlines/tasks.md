# Tasks

## 1. Cursors and access materialization

- [x] 1.1 Split the shared slow-device cursor in `Machine` into per-device cursors (`timers_last_cycle`, `sio0_last_cycle`, `cdrom_last_cycle`), remove the shared hblank/VBlank cursor assumption, and update scheduled-run start, reset, and slow service to advance each device by its own exact delta. Verify with `cmake --build --preset x64-windows-rel` and `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.
- [x] 1.2 Implement per-device materialization helpers that advance the addressed device from its cursor to `cpu.cycles_total` (timers with GPU hblank/VBlank dependency, SIO0 window, CD-ROM state transitions, GPU scanlines/VBlank, DMA, MDEC, cycle-clock SPU), update cursors and IRQ lines, and skip when `scheduler_started` is false. Verify with a scheduled-vs-precise differential test whose register reads occur after long idle intervals.
- [x] 1.3 Hook materialization into `machine_*_read`/`machine_*_write` and `machine_service_immediate` so reads/writes use current state and clearing a CD cause or re-arming SIO0 takes effect before the next block. Verify targeted tests for timer read after idle, CD cause-clear promotion, and SIO0 read/write within an overshooting block, then run `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.
- [x] 1.4 Regenerate or update `src/platform/debug_state_schema.inc` and `docs/debug-state.md` if new `Machine` cursor fields change the exposed debug state. Verify via `tools/gen_debug_state.py` (if used by the repo workflow) and the existing debug-state tests in `slopstation_test`.

## 2. Exact device deadline queries

- [x] 2.1 Implement the timer next-event query for system clock, Timer2 prescaler, Timer0 dotclock, hblank source, compare/overflow, gating transitions (`GATM` 1/3), and pulse `INTF` restoration, plus `timers_needs_hblank`. Add differential tests against `machine_step` for free-running, target-equals-counter, overflow, prescaler, dotclock, and gated/hblank modes; verify with `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.
- [x] 2.2 Implement the SIO0 transfer-window next-event query and verify expiry, stale acknowledge before expiry, re-arm on a later byte, and no deadline when idle with targeted tests in `slopstation_test`.
- [x] 2.3 Implement the CD-ROM next-event query over pickup/promotion/spacing/seek/sector timers and runnable queued transitions, and verify pickup expiry, sector spacing at single/double speed, seek completion, cause clearing, and idle no-deadline cases with tests in `slopstation_test`.
- [x] 2.4 Coalesce GPU deadlines to the next VBlank start or field boundary unless a timer consumes hblank ticks, keeping scanline hblank counts exact; add a `--trace-dev`-only 768-cycle sampling cap. Verify scanline/field/VBlank timing, hblank-dependent timers, and trace sampling with tests and `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.

## 3. Scheduler integration and validation

- [x] 3.1 Replace the fixed slow-deadline slot in `machine_deadlines`/`machine_run` with the per-device timer/SIO0/CD-ROM deadlines, preserve same-cycle service priority (GPU, slow devices, MDEC, DMA, SPU, IRQ sync), and remove the 768-cycle slow wake from normal runs. Verify existing deadline tests are updated and pass with `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.
- [x] 3.2 Add integration differential tests comparing scheduled runs against `machine_step` over long idle runs with timer interrupts, SIO0 controller windows, CD-ROM commands/seeks/sector reads, DMA, MDEC, SPU, late block overshoots, and same-cycle events; verify exact device totals and register readbacks, then run `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`.
- [x] 3.3 Run the benchmark/profile workload and confirm scheduled-run device service counts drop with no throughput regression, using the built `slopstation_bench` target and `--profile` reporting.
- [x] 3.4 Run the CPU and GPU regression ROM suites available in this checkout (PeterLemon CPU manifest and GPU suite) to confirm no timing-regression failures.

## Workflow follow-up

- Archive the change after implementation and verification are complete.
- Confirm the archived specs reflect the implemented exact-deadline and materialize-on-access behavior.
