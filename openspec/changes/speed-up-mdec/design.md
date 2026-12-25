# Design

## Context

See `proposal.md` - Why. `mdec_drain_macroblock` decodes six 8x8 coefficient
blocks from the compressed halfword stream (`rl_decode_block`), runs `idct_fast`
when `scale_standard` or the naive `idct` otherwise, then `compose_macroblock`
converts 16x16 pixels from Y/Cb/Cr (blocks 0/1 chroma, blocks 2-5 luma) to
24bpp RGB or 15bpp RGB555 and appends to `Mdec::output`. The `Mdec` struct and
its input/output buffers live in the persistent machine arena; decode work is
incremental per macroblock (`MDEC_MB_CYCLES`). The scalar implementations are
the correctness oracle for all SIMD work.

## Goals / Non-Goals

**Goals:**

- Speed up compose, standard IDCT, and RL decode while producing bit-identical
  output bytes and status/timing behavior.
- Keep all temporary block/pixel data on the stack or in existing arena-owned
  `Mdec` buffers; no heap allocation.
- Fall back to scalar code whenever a SIMD path is unavailable or its arithmetic
  cannot be proven identical.

**Non-Goals:**

- No new MDEC commands/registers, no change to `MDEC_MB_CYCLES` or macroblock
  scheduling, no reverb/unrelated decode features.
- No DMA transfer restructuring (device transfer change).
- No change to quant/scale table loading or command reset behavior.

## Decisions

### D1. Exact SIMD/YUV compose

Convert four (or eight) pixels per SSE2 batch using the same expression order
and rounded values as the scalar code:

- hoist chroma computation to each 2x2 group (blocks 0/1 are 8x8 upsampled, so
  the same `cr`/`cb` serves four adjacent pixels) without changing luma indexing;
- convert s16/s32 luma and chroma values to f32, perform `1.402f`, `0.3437f`,
  `0.7143f`, `1.7754f` products/adds in the same order and precision, apply the
  scalar `round_s32` equivalent (`value + 0.5f` for non-negative, `value - 0.5f`
  for negative, then truncate toward zero with SSE2 `cvttps2dq`), and clamp to
  `[-128, 127]` before the unsigned `+128` adjustment;
- pack 24bpp bytes or 15bpp halfwords into the output buffer with the same
  `depth`, `signed_output`, and `bit15` rules and the same output-capacity
  bounds check. Keep a scalar reference helper and compare every output byte in
  randomized tests; if any CPU/compiler difference appears, fall back to the
  scalar compose path.

### D2. IDCT fast path and fallback

The standard AAN `idct_fast` performs rows and columns with s64 intermediates
(`MDEC_C2..C5`, `MDEC_FAST_ROUND`) and a final `(value + 2048) >> 12` clamp. Add
an SSE2 implementation that processes multiple lanes with 32x32→64-bit
multiplies (`pmuludq`/equivalent) and arithmetic shifts, preserving the exact
operation order and 64-bit rounding. Only use it on the standard scale path; keep
the scalar `idct_fast` as the oracle and fallback for lanes/extremes that are not
proven safe. For the custom-scale `idct`, unroll/vectorize only if measured and
exact; otherwise leave it scalar and document the decision.

### D3. RL decode cleanup

Make `rl_decode_block` cheaper without altering semantics:

- zero the 64-coefficient block with `mem_zero` (same 256-byte result);
- hoist `scale_standard` and initialize the scalezag/quant pointers once per
  block rather than per coefficient;
- replace repeated `half_at` shifts/bounds and per-iteration branches with
  cursor-local arithmetic while preserving `0xFE00` padding skip, `q_scale == 0`
  value rules, `sign10`, clamp `[-0x400, 0x3FF]`, block end when `k > 63`, and
  partial-stream `Finished` returns when a stream ends in trailing padding or
  mid-macroblock;
- replace the `/8` rounding division with the compiler-proven equivalent
  truncation sequence (or retain `/8` if the compiler already emits optimal
  code) and branchless clamp where exact.

### D4. Memory/lifetime and timing

No new persistent allocation is needed; existing `blocks[6][64]` and
`pixels[6][64]` stack arrays remain bounded per macroblock. `Mdec` input/output
buffers and `decode_cycles` state remain unchanged. SIMD paths must preserve the
same macroblock completion point so `MDEC_MB_CYCLES` incremental timing and
`mdec_status`/DMA waiting behavior do not change.

## Risks / Trade-offs

- [Floating-point compose differs by a rounding unit or order of operations] ->
  Keep operation order identical to scalar and verify exhaustive/randomized
  blocks plus golden output; fall back scalar on mismatch or unsupported
  compiler flags.
- [SIMD 64-bit IDCT arithmetic overflows/differs] -> Prove lane ranges or fall
  back to scalar; compare all six blocks' pixels over random extremes,
  all-zero high-frequency, DC-only, and saturation cases.
- [RL decode optimization changes padding/partial-stream handling] -> Test
  truncated streams, `0xFE00` runs, `q_scale==0`, non-standard scale, and
  single-coefficient blocks against the scalar reference.
- [Output capacity boundary changes] -> Preserve the exact
  `output_bytes + 256 * bytes_per_pixel` / macroblock 512-byte checks and
  `Drain::Finished` behavior.
- [SIMD code size/complexity on rare paths] -> Prioritize compose and standard
  IDCT; keep scalar fallback for uncommon depth/mode combinations.

## Migration Plan

Land compose optimization and its differential tests first, then standard IDCT,
then RL decode cleanup; keep each group independently revertible with identical
output hashes.
