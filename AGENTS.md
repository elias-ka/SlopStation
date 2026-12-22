# SlopStation

PlayStation 1 emulator, C++23.

## Layout

- `src/` — the emulator (`slopstation`): `core/` foundation, `emulator/` hardware,
  `platform/` host, `app/` + `cli/` frontends, `tests/` ROM runners, `tools/`
  benchmark/debug client. All emulator work belongs here.
- `openspec/` — source of truth for intended behavior and in-flight changes.
- `docs/` — debugging (`debugging.md`, `agent-debugging.md`), logging, launcher.
- `roms/` — BIOS images (your own, see README) and `tests/` ROM suites and
  manifests (submodules).
- `tools/` — Python benchmark and debug-schema generator scripts.
- `ps1_docs/` — local, read-only, gitignored psx-spx hardware reference. Do not
  edit it or add it to the build.
- `externals/`, `cmake/` — CPM dependencies and shared CMake helpers.
- `.agents/skills/` — generated OpenSpec skills; do not edit by hand.

## Emulation level

**High-level emulator:** optimize for observable boot/game progress, not
hardware/BIOS fidelity. Stop emulating a subsystem once visible behavior works.

- Disc games boot through the real BIOS shell (BIOS reads `SYSTEM.CNF`,
  initializes the CD-ROM, loads and starts the boot executable); a host `--exe`
  and the test ROMs use the PS-EXE sideload hook. No game-specific boot shims —
  fix the hardware behavior the guest uses.
- Do not reverse-engineer or emulate BIOS internals (kernel exception/TCB
  handling, scheduler, CD command/IRQ protocol, memory-card protocols). Emulate
  the CPU and devices/commands booted software actually uses.
- `ps1_docs/` is reference, not a mandate — do not turn every documented
  register or timing into a task. Validate with BIOS/games/test ROMs and visible
  output. Cycle accuracy, per-word DMA timing, and undocumented edge cases are
  not goals.
- If a low-level investigation costs more than the high-level alternative,
  switch to the high-level approach and record the trade-off.

## Build and test

Windows presets require an MSVC developer prompt (`cl.exe` is called directly).
For Linux, replace `x64-windows` with `x64-linux` below. Prerequisites
(Windows: CMake 3.30+ (through 4.4), Ninja, MSVC; Linux: clang, Ninja, X11/ALSA headers) and
the configure-time CPM fetch are in README "Building" — that section is
authoritative if it and this file ever disagree.

```sh
cmake --preset x64-windows
cmake --build --preset x64-windows-rel
ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure
./out/build/x64-windows/bin/slopstation_test_peterlemon --manifest roms/tests/peterlemon_cpu_tests.txt
```

The build preset builds all targets (`slopstation`, `slopstation_cli`, `slopstation_dbg`, test runners,
`slopstation_bench`) — do not pass an explicit `--target` subset. `slopstation` is the windowed
app, `slopstation_cli` the headless CLI; `-DSLOPSTATION_BUILD_SDL=OFF` builds the CLI and its
tools without SDL.

Run: a BIOS image of exactly 512 KiB is required (not shipped). Headless:
`slopstation_cli <bios> --cd game.cue` or `--exe program.exe`. For headless inspection
(state, trace, VRAM, screenshots) use the `slopstation_dbg` JSON agent interface —
see `docs/agent-debugging.md` (LLDB: `docs/debugging.md`).

- Unit tests (`slopstation_test`) are only for foundation/library code (`Arena`, `Str`,
  diagnostics, platform memory). Do not add CPU/bus/machine/GPU hardware unit
  tests — validate hardware behavior with the test ROMs.
- PeterLemon `CPUTest/CPU` (above) is the primary CPU regression suite;
  JaCzekanski TTY tests in `slopstation_test_cpu` cover BIOS/TTY.
- `ctest` ROM suites are gated in `src/CMakeLists.txt`: `slopstation_peterlemon_cpu` and
  `slopstation_gpu` need their manifests; `slopstation_jaczekanski_cpu`, `slopstation_amidog_cpu`, and
  `slopstation_spu_*` additionally need `roms/SCPH1001.BIN` and the submodule ROMs. A
  green run without those files may have run almost nothing — check which
  suites were registered.

## Spec workflow

`openspec/specs/<domain>/<name>/` holds main specs; `openspec/changes/` holds
in-flight changes (proposal, spec delta, design, tasks), archived to
`openspec/changes/archive/` when complete. Keep the active change's tasks
current.

Trivial changes (typos, comments, one-line fixes) may skip the proposal step.
Everything else: `/opsx-propose <change-name>` → `/opsx-apply` → verify the
implementation against the change (build/tests above, tasks complete) →
`/opsx-archive`.

## Delegation

- Split work into ~2–4 independent tasks, not one per file.
- Delegate read-only work (investigations, `ps1_docs`/spec summaries, reviews):
  children report observations, the parent decides.
- Never let two agents edit the same files. Parallel writers get separate
  worktrees and disjoint files/capabilities; prefer one writer plus readers.

## Git

Small, frequent commits — large multi-purpose commits are the default failure
mode. Commit directly to `main` with small commits; no feature branch or PR is
required (use a branch + worktree only for parallel writers, per Delegation).

- One commit, one purpose: commit each logical change as soon as it builds and
  relevant tests pass; do not mix unrelated fixes, refactors, formatting, and
  behavior changes. Keep refactors separate from behavior changes so either can
  be reverted alone. Prefer several small commits over one squash; subject is
  one short imperative line.
- Commit before switching tasks, handing work to another agent, or leaving a
  worktree. Do not commit generated output, build artifacts, or `ps1_docs/`.

## PS1 hardware reference

`ps1_docs/` (psx-spx) is the authoritative hardware reference — reference data
only, never edited or put in the build. Read only pages relevant to the task
(start at a subsystem index when one exists; skip `.svg` diagrams unless a
visual is needed): `system/` (memory map, interrupts, DMA, timers), `cpu/`
(CPU, GTE, MDEC), `gpu/`, `spu/`, `cdr/`, `sio/` (controllers/memory cards),
`kernelbios/`, `pio/` (expansion/cheat devices). Usual starting points:
`system/memorymap.md`, `system/iomap.md`, `hardwarenumbers.md`,
`gpu/index.md`, `kernelbios/index.md`,
`sio/controllersandmemorycards/index.md`.

When implementing/debugging a subsystem: read the matching pages first (note
registers, command lengths, timings); name constants/bit layouts after the
docs and cite the doc path near non-obvious details (e.g.
`// ps1_docs/gpu/render-polygon-commands.md`); cover documented fixed behavior
(ranges, command sizes, masks) per "Build and test" above. Prefer the docs
over recollection; note discrepancies with observed behavior rather than
guessing.

## Conventions

- Types/structs/unions/enums: `PascalCase`. Functions/methods/variables/
  members: `snake_case`. Constants/macros: `UPPER_CASE` where practical
  (allocation helpers like `push_array` intentionally read like functions).
- No formatter is configured (no `.clang-format`/`.editorconfig`); match the
  surrounding style and do not reformat untouched code.
- Prefer plain functions/data over templates, but use templates where they
  meaningfully avoid code duplication, such as custom containers.
- Memory is arena-based: `arena_create`/`arena_destroy` for long-lived
  allocators; `push_array`, `push_struct`, `push_bytes`, `arena_push` instead
  of `new`/`malloc`/`std::vector`. `push_*` starts object lifetimes — no
  placement new or `reinterpret_cast` construction on top. Temporaries:
  `ScratchGuard` (or `scratch_begin`/`scratch_end`); guards are
  non-copyable/non-movable and must not outlive their arena. Non-arena
  resources (`FILE*`, OS handles, SDL objects): `DEFER({ ... });` with a
  braced block, declared after the objects it uses, no control flow in the
  body, never two guards on one line. `goto` is not the cleanup style.
- `Str` is a non-owning view (`char const*` + length); use `str_clone`,
  `str_concat`, `str_join` to arena-own bytes. Use `mem_copy`, `mem_move`,
  `mem_set`, `mem_zero`; plain `memcmp` for comparisons.
- `CHECK` for release-critical invariants (bounds, alignment, capacity,
  corrupting dereferences) and cold host boundaries; `DCHECK` for contracts in
  per-access paths (bus, CPU, device read/write/step); `NOTREACHED()` for
  impossible paths. No `<cassert>`/`assert` in the emulator.
- Log through `slop::log` (`LOG_INFO(Channel, ...)` etc. from `src/core/log.h`;
  levels/channels in `docs/logging.md`). `std::print`/`std::println`/
  `std::format` only for help/version/prompts and other cold host output. Keep
  all of them out of the arena core and hot paths.
- `win32_base.cpp`/`posix_base.cpp` are the platform translation units (CMake
  selects one); keep OS headers there, not in `base.h`.

### Data-oriented core

Hard rule: no C++ exceptions or RTTI in the core (targets are built with both
disabled).

- Plain structs with public fields; behavior in free functions taking explicit
  context (`cpu_step(Cpu *, Bus *)`, not `cpu.Step()`).
- No inheritance, virtual dispatch, pimpl, `std::unique_ptr`, or
  `std::function`. Prefer arrays/indices over object graphs.
- Hot data stays contiguous and arena-owned: no per-access allocation or
  pointer-chasing. Use data-driven dispatch tables (bus regions, opcodes,
  devices). Small single-purpose functions, without fragmenting hot paths into
  trivial calls.
- Justify any deviation in the change's `design.md`.
