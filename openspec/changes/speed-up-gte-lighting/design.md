# Design

## Context

See `proposal.md` - Why. `gte_execute` dispatches MIPS COP2 commands into
scalar helpers. `gte_rtpt_fast` already builds an SSE2 path for three vertices
by proving a conservative bound over the transform matrix, vertices, and
translation, then processing three vertices in 32-bit lanes with `madd_epi16`
and `gte_clamp_epi32`; the scalar `gte_rtp` remains the oracle and fallback.
The lighting commands build on `gte_apply_light` (3x3 `l` matrix times a
vector), `gte_apply_color_matrix` (3x3 `lr` matrix times IR plus `bk << 12`),
`gte_apply_primary` (RGB times IR), and `gte_apply_depth_cue` (MAC/FC/IR0
interpolation). `gte_write_color_fifo` shifts RGB FIFO entries and clamps
MAC1..MAC3. All GTE state lives in the `Gte` struct inside `Cpu` in the
persistent arena; no new persistent memory is needed for SIMD locals.

## Goals / Non-Goals

**Goals:**

- Accelerate the common in-range lighting/color commands to 2-3x or better
  while matching scalar output, flags, and FIFO/IR/MAC state bit-for-bit.
- Use conservative bounds like `gte_rtpt_fast` so any command that can hit
  44-bit MAC wrap, overflow flags, or clamping falls back to scalar.
- Keep `gte_execute` and external COP2 APIs unchanged.

**Non-Goals:**

- No change to GTE command cycles, register access, divide/UNR math, or flag
  bit definitions.
- No new AVX2 requirement; SSE2 remains baseline and any wider path is
  optional/bench-gated.
- No full rewrite of all GTE commands; target the measured lighting/triple
  paths first, then extend only if evidence supports it.

## Decisions

### D1. Three-vector SSE2 layout and conservative range gate

Represent the three input vectors (`v[0..2]` or `ir[1..3]` for matrix stages) as
four-lane SSE2 vectors of 32-bit products when inputs fit s16, mirroring the
RTPT layout: pack x/y lanes with `madd_epi16` against repeated matrix rows, add
the translation term in 32-bit lanes, then apply the scalar-equivalent shift
(`>= sf*12`) and clamping with `gte_clamp_epi32`-style per-lane operations.
Before using the vector path, compute a conservative bound for every matrix
term and translation (as RTPT does) and require that each intermediate and
final MAC value fits the 32-bit/44-bit safe range with no saturation/mac flag
possible. If the bound fails, run the existing scalar sequence for all three
vectors; never mix scalar/vector state for one command except through the same
documented per-vector output order.

For `NCT`/`NCDT`/`NCCT`, compute per-vector rows only after proving the stage
bound; write `mac[1..3]`, `ir[1..3]`, and color FIFO entries in the exact
hardware order after each vector (FIFO shifts are observable). `lm`/`sf` are
command-wide scalars, so pass them into the vector clamp/shift helpers.

### D2. Vectorized light matrix, color matrix, primary, and depth cue

- `gte_apply_light`: vector path multiplies `l` rows by the three input vectors
  in parallel; exact scalar MAC checks/IR clamps are used when the bound is not
  safe. Keep the scalar function as the differential reference.
- `gte_apply_color_matrix`: handle `bk << 12` plus `lr * ir` with the same
  bound gate; preserve the scalar term order and `check_mac` accumulation, which
  matters for overflow flag behavior when a bound fails (fallback covers it).
- `gte_apply_primary` and depth-cue math can use SSE2 3-lane arithmetic when
  bounded; depth-cue intermediate `(fc << 12) - mac` is clamped/flagged even
  when the final value fits, so its bound gate must include that intermediate.
- Single-vector commands (`NCS`/`NCDS`/`NCCS`/etc.) may share the same
  staged helpers; only the three-vector copy loop changes. `gte_nclip`,
  `avsz3/4`, `op`, `sqr` are cheap and stay scalar unless benchmark evidence
  shows otherwise.

### D3. MVMVA and quirks

`MVMVA` has a single output vector; a 3-lane SSE2 dot-product with bounded
inputs can still remove scalar multiplies, but the `mx == 3` reserved matrix
and `cv == 2` far-color quirk must keep the existing scalar behavior and flag
sequence. Implement only if the bound gate and differential tests are clean;
otherwise leave `MVMVA` scalar and document the measured trade-off.

### D4. Exactness verification

Maintain the scalar functions as the oracle. Add a differential harness that
generates random `Gte` states across `sf`, `lm`, matrices, vectors, IR, RGB,
BK/FC/TR, commands, and saturation/overflow edge cases, compares all `Gte`
fields (`flag`, `mac`, `ir`, `rgb`, `sz`, `sxy`, `s_mac0`, `s_mac3`, `otz`) and
`gte_command_cycles` before/after; run it for every vectorized command. The
existing `--path gte` checksum must remain identical.

## Risks / Trade-offs

- [Vector path misses a 44-bit wrap or flag while still producing the same
  final value] -> Bound every intermediate/term, including depth-cue and color
  matrix stages; fall back scalar when any term can exceed the safe range.
  Randomized overflow tests and flag checks gate acceptance.
- [FIFO/IR update order differs across vectors] -> Keep vector computation
  per-vector for observable state writes and FIFO shifts; only parallelize the
  independent arithmetic across the three vectors.
- [SIMD clamp differs on negative values or `lm` range] -> Use the same
  signed saturation predicates as `gte_clamp_epi32` and add exhaustive edge
  tests for `-0x8000`, `0x7FFF`, `sf=0/12`, `lm=0/1`.
- [MVMVA far-color quirk] -> Keep quirk cases on the scalar path; do not
  optimize away documented hardware behavior.
- [Code size/template growth] -> Use explicit helpers for common stages rather
  than per-command template explosion; measure compile size and keep scalar
  fallback.

## Migration Plan

Land the vector light/color/primary stages and three-vector commands first,
with differential tests and benchmark gates; then evaluate MVMVA/NCT/etc. and
keep only measured wins. No persistent data migration.
