# SlopStation

PlayStation 1 emulator, C++23. Only x86-64 hosts are supported. High-level
emulator: optimize for observable boot/game progress, not hardware fidelity.
## Layout
`src/` — emulator (`slopstation`): `core/`, `emulator/`, `platform/`, `app/`,
`cli/`, `tests/`, `tools/`. `openspec/` — specs and changes. `docs/` — debugging
(`debugging.md`, `agent-debugging.md`), logging, launcher. `roms/` — BIOS/test
ROMs. `ps1_docs/` — local, read-only, gitignored psx-spx reference (never edit
or build). `externals/`, `cmake/` — CPM deps and CMake helpers. `tools/` —
Python benchmark and debug-schema scripts.
## Build and test
Windows presets need an MSVC developer prompt; Linux uses `x64-linux`.
Prerequisites: README "Building" (authoritative).
```sh
cmake --preset x64-windows
cmake --build --preset x64-windows-rel
ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure
./out/build/x64-windows/bin/slopstation_test_peterlemon --manifest roms/tests/peterlemon_cpu_tests.txt
```

The preset builds all targets (`slopstation`, `slopstation_cli`,
`slopstation_dbg`, test runners, `slopstation_bench`); do not pass `--target`.
`-DSLOPSTATION_BUILD_SDL=OFF` skips SDL. A 512 KiB BIOS image is required;
headless: `slopstation_cli <bios> --cd game.cue` or `--exe program.exe`;
`slopstation_dbg` handles state, trace, VRAM, screenshots
(`docs/agent-debugging.md`). `slopstation_test` covers foundation/library code
only — hardware coverage belongs in test ROMs (PeterLemon `CPUTest/CPU`;
JaCzekanski TTY in `slopstation_test_cpu`). ctest ROM suites need manifests/
BIOS/submodule ROMs; a green run without them may have run almost nothing.
## Spec workflow
`openspec/specs/<domain>/<name>/` holds main specs; `openspec/changes/` holds
in-flight changes (proposal, spec delta, design, tasks), archived when complete.
Keep active tasks current. Trivial changes (typos, comments, one-line fixes) may
skip the proposal; otherwise `/opsx-propose <name>` → `/opsx-apply` → verify →
`/opsx-archive`.
## Delegation and Git
Split work into ~2–4 independent tasks. Delegate read-only work; children report
observations, the parent decides; never let two agents edit the same files.
Small frequent commits directly on `main`; no branch/PR required. One commit,
one purpose: commit each change once it builds and tests pass; keep refactors
separate from behavior changes. Never commit generated output or `ps1_docs/`.
## PS1 hardware reference
`ps1_docs/` is authoritative: read relevant pages (`system/` memory map,
interrupts, DMA, timers; `cpu/` CPU/GTE/MDEC; `gpu/`, `spu/`, `cdr/`, `sio/`,
`kernelbios/`, `pio/`; skip `.svg` unless needed); start at
`system/memorymap.md`, `system/iomap.md`, `hardwarenumbers.md`, `gpu/index.md`,
`kernelbios/index.md`, `sio/controllersandmemorycards/index.md`. Name
constants/bit layouts after the docs and cite doc paths near non-obvious details;
note discrepancies instead of guessing.
## Conventions
- Naming: `PascalCase` types, `snake_case` functions/variables/members,
  `UPPER_CASE` constants/macros where practical.
- Formatting: `src/.clang-format` (LLVM, 2-space, 80 col) governs `src/`; format
  touched files; keep mass reformatting in its own commit.
- Casts: C-style casts are the convention (`-Wold-style-cast` disabled). Use
  explicit widths (`u8..u64`, `s8..s64`, `iz`/`uz`); no plain `int`/`long`/
  `size_t` in `emulator/`/core except OS/stdio boundaries.
- Templates: use for compile-time specialization of hot loops (width, sign, mode
  flags, branchless variants), per-opcode families, and containers/helpers; keep
  instantiations documented and compile times measured; use plain functions/data
  for runtime dispatch.
- Memory: emulator state and hot data are arena-based (`arena_create`/
  `arena_destroy`, `push_array`/`push_struct`/`push_bytes`/`arena_push`; no
  `new`/`malloc`/`std::vector` in `emulator/` and spdlog-free core). Host/app/
  platform/tools/tests may use STL/heap. `push_*` starts object lifetimes (no
  placement new/`reinterpret_cast` construction); emulator hot paths allocate
  nothing; `ScratchGuard` is for host temps. Non-arena resources use
  `DEFER({ ... });` (braced block after the objects it uses, no control flow,
  never two on one line); `goto` is not cleanup style.
- `Str` is a non-owning view; `str_clone`/`str_concat`/`str_join` own bytes in
  an arena; use `mem_copy`/`mem_move`/`mem_set`/`mem_zero` and plain `memcmp`.
- Checks: `DCHECK` in per-access/per-op helpers (off under `NDEBUG`); `CHECK`
  for state-transition/bounds invariants and cold host boundaries (never in
  per-instruction/per-pixel loops); `NOTREACHED()` for impossible paths. No
  message expressions, no `<cassert>`/`assert` in the emulator.
- Logging: `slop::log` (`src/core/log.h`) is the one formatting path in core;
  spdlog is confined to `core/log*`; direct `std::print`/`std::format` only for
  cold host output. Keep both out of hot paths.
- `win32_base.cpp`/`posix_base.cpp` are the platform TUs; keep OS headers there,
  not in `base.h`. Data-oriented rules apply to `emulator/` and spdlog-free
  `core/`; `core/log*` and `core/str_format.h` are sanctioned exceptions;
  app/debug/tools may use STL and OOP.
### Data-oriented core
No C++ exceptions or RTTI in core (`/EHs-c- /GR-`, `-fno-exceptions -fno-rtti`).
- Plain structs with public fields; behavior in free functions with explicit
  context (`cpu_step(Cpu *, Bus *)`, not `cpu.Step()`).
- No inheritance, virtual dispatch, pimpl, `std::unique_ptr`, or `std::function`
  in `emulator/` or spdlog-free core (logging is exempt). Subsystem boundaries
  use function-pointer tables with `void* ctx` (`Region`, `JitBackend`,
  `SpuAudioSink`); inner dispatch uses `switch` on dense enums or `BitField`
  opcodes. Prefer arrays/indices over object graphs.
- Hot data stays contiguous and arena-owned: no per-access allocation or
  pointer-chasing. Data-driven dispatch tables; small single-purpose functions
  without fragmenting hot paths.
- x86-64 only (asserted in `base.h`): SSE2 is baseline; use SSE2 intrinsics
  directly without arch guards. Wider ISA (SSSE3/SSE4.1/AVX2) needs runtime CPUID
  dispatch. No architecture-specific compile flags (`-march`, `-mtune`, `/arch`,
  fast-math, etc.); flags are benchmarked in `BENCHMARK.md`. Keep scalar
  reference paths for differential tests; keep floating point out of hot paths
  (hardware conversions like MDEC excepted).
- Layout: pin fixed-size hot structs with `static_assert`; `BitField` unions
  model hardware registers; `mutable` only for host stats counters. Field
  changes in `Machine`/`Bus`/`Cpu`/etc. require regenerating the debug schema
  (`python tools/gen_debug_state.py`, checked by `slopstation_debug_state_check`).
- JIT: `cpu_run_block` is the semantic reference; every JIT op differential-
  tests against it; failed `JitEncoder` emits fall back to interpretation,
  never trap. asmjit headers stay in `slopstation_jit`.
- Justify deviations in the change's `design.md`.
