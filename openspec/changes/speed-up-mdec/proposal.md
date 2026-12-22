# Proposal

## Why

MDEC decoding is still scalar: `compose_macroblock` converts YUV to RGB one
pixel at a time with several floating-point operations and byte stores,
`idct_fast` runs a scalar 80-multiply AAN transform per block (six blocks per
macroblock), the non-standard `idct` fallback is a naive 64x64
multiply-accumulate loop, and `rl_decode_block` walks coefficients with repeated
bounds checks and per-coefficient arithmetic. Full-motion video and other MDEC
content execute one macroblock per `MDEC_MB_CYCLES`, so decode throughput
directly determines whether FMV and MDEC-driven scenes stay within the host
budget.

## What Changes

- Optimize YUV-to-RGB macroblock composition by hoisting the shared 2x2 chroma
  samples, vectorizing the floating-point conversion/packing (SSE2 baseline with
  exact scalar fallback), and preserving bit-identical 15bpp/24bpp output for
  signed and unsigned modes.
- Vectorize the standard `idct_fast` rows/columns and final shift/clamp with
  exact 64-bit AAN arithmetic and rounding; optimize or vectorize the custom
  scale `idct` fallback as measured, retaining the scalar reference.
- Optimize `rl_decode_block`: `mem_zero` block setup, hoisted standard-scale
  branch and combined lookup tables, exact fast division/clamping, and tighter
  cursor/bounds handling while preserving all padding, escape, partial-block, and
  error behavior.
- Add a synthetic MDEC decode benchmark and bit-exact output tests over
  representative/random compressed streams, plus existing MDEC test ROMs and
  golden GPU/video checks.

Explicitly out of scope: changing MDEC command/status/register semantics,
`MDEC_MB_CYCLES` timing or incremental decode scheduling, DMA transfer mechanics
(covered by the device/GPU transfer change), video output/rendering, or
changing quant/scale table rules.

Affected subsystem: MDEC (`src/emulator/mdec.cpp`, `src/emulator/mdec.h`) and
benchmark/tests.

Hardware references: `ps1_docs/cpu/mdec/macroblockdecodermdec.md` (command
protocol, RL decode, fast IDCT, scalezag, output formats),
`ps1_docs/gpu/video-memory-vram.md` (15bpp/24bpp VRAM formats used by encoded
output).

## Capabilities

### New Capabilities

- None. This is an internal MDEC performance change with no guest-visible
  output or timing change; `.openspec.yaml` sets `skip_specs: true`.

### Modified Capabilities

- None.

## Impact

- `src/emulator/mdec.cpp`: macroblock compose, IDCT, RL decode helpers and
  scalar reference paths.
- `src/emulator/mdec.h`: internal helper declarations only if needed; public
  MDEC API unchanged.
- `src/tools/benchmark.cpp`: optional `--path mdec` synthetic workload.
- Tests: MDEC decode/output differential tests and existing MDEC ROM suites.
