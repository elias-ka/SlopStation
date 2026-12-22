# Design

## Context

See `proposal.md` - Why. The SPU has 24 `SpuVoice` structs (registers, envelope,
history/decoded block, ADPCM state) and a `Spu` sample tick that loops active
voice bits, calls `voice_env_tick`/`voice_output`/`gauss_interpolate` per voice,
mixes stereo channels, handles CD audio, and pushes into a 256-frame stage
buffer. `spu_step` advances `cycle_accum` and calls `spu_sample_tick` once per
768 cycles; `spu_advance_frames` calls `spu_step` with a large cycle count so it
already runs the loop in one call, but each iteration still pays per-frame
setup. The archived SPU change established that naive per-voice SSE2 Gaussian
and cross-voice AVX2 gather/transpose were slower on the measured state layout;
baseline x64 flags stay unchanged.

## Goals / Non-Goals

**Goals:**

- Cut per-frame overhead in the SPU hot loop and bulk CD audio/DMA paths while
  producing bit-identical stereo output, register reads, memory, IRQ latches,
  and cycle timing.
- Keep all data in existing `Spu`/`SpuVoice` storage or fixed-size fields
  allocated from the persistent machine arena; no general heap allocation.
- Establish a synthetic SPU benchmark and audio hash gate for every group.

**Non-Goals:**

- No change to SPU register semantics, key-on/key-off timing, sample rate,
  reverb/capture scope, or ADPCM/Gaussian formulas.
- No full SoA voice-layout rewrite in the first pass; if cross-voice SIMD is
  later attempted, it must be a measured, independently revertible change that
  preserves voice-visible state.
- No host audio output/resampling change.

## Decisions

### D1. Block sample loop with hoisted state

Introduce a frame-block driver used by both `spu_step` and
`spu_advance_frames` that processes `frames` samples per call. Inside the block:

- resolve noise, pitch modulation, sweep, and plain mode once per block and
  select the existing plain vs general voice loop accordingly; switch per
  sample only when a voice state can change that classification (e.g. active
  mask, PMON/NON/SWEEP masks, control enable);
- keep `pending_mask` processing at the start of each sample or at the exact
  sample boundary where KON/KOF takes effect; do not merge pending events across
  samples;
- hoist main-volume/enable and CD-source state where they do not change during
  the block, but preserve the documented per-sample asserts and register reads;
- write stage frames directly into the existing `stage[SPU_STAGE_FRAMES * 2]`
  buffer and flush on the same frame boundary (or flush at block end in host
  mode as today).

The existing single-sample helper remains as the exact reference for
differential tests and rare state changes.

### D2. Envelope and voice-loop reductions

`voice_env_tick` currently adds `env_inc`, masks the counter, and branches on
`env_phase` for every active voice every sample. Add a per-voice cached
`env_next_sample`/remaining-count or equivalent fast check:

- when `env_inc` is zero (never-steps) or the counter cannot cross `0x8000`
  within the next sample, skip the full tick bookkeeping and keep the current
  `env_level`;
- when an envelope phase transition is expected (near threshold), run the
  exact existing tick path;
- update the cached count whenever the envelope phase, level, or ADSR registers
  change, and whenever `voice_env_begin`/`voice_env_refresh` runs.

The active-voice iteration stays mask-driven (`countr_zero`); do not scan all
24 voices when only a few are active. Keep the per-voice `out` write for pitch
modulation dependencies and register visibility.

### D3. ADPCM decode and CD audio pull

- Extend the SSE2 filter-0 decoder to cover shifts outside its current
  `shift <= 12` condition, or dispatch the remaining shifts to an unrolled
  nibble-LUT path with identical `((s16)(nibble << 12)) >> shift` arithmetic.
  Keep the scalar filter 1-4 path as the exact oracle; optimize its inner loop
  (precompute per-block shift/filter constants, unroll two nibbles, avoid
  redundant clamps via the documented saturating range).
- Add a bulk CD audio interface: `cdrom_cdda_frame`/XA can render `N` stereo
  frames into a small fixed staging buffer (e.g. 256 frames, stored in the
  existing `Spu`/`Cdrom` arena object) when `N` is requested by the block
  driver. If no CDDA/XA playback is active, return without per-frame work. If
  playback is active, reproduce `cdrom_xa_frame` resampling, XA queue popping,
  interpolation, ATV mix, and mute behavior exactly, including the `xa_phase`
  fractional accumulator and one-sector-ahead behavior.
- `machine_audio_sync`/`spu_advance_frames` already requests a block of frames;
  route it through the same driver. For cycle-clock runs, the SPU's
  `cycle_accum` still yields the exact sample count; the driver processes the
  same samples in a block only when no register/IRQ interrupt requires
  mid-block servicing (the scheduler change owns wakeups).

### D4. Bulk SPU DMA transfers

Add `spu_transfer_read_words`/`write_words` (or a chunk helper) that transfers
the largest aligned contiguous run before the 512 KiB wrap, preserving the
bytewise little-endian layout and current transfer cursor/address semantics.
Use it from `dma_run_spu` for both directions when the SPU transfer mode matches
and the source/destination run is contiguous; fall back to the existing word
helper at wrap/odd boundaries and when tracing is active. `spu_drain_fifo` can
use the same contiguous helper for its queued halfwords while preserving
manual-write drain ordering.

## Risks / Trade-offs

- [Block loop changes KON/KOF or noise/sweep timing] -> Process pending voice
  events at the exact sample boundary and differential-test key-on/key-off,
  sweep, noise, PMON, and envelope sequences against the scalar sample tick.
- [Envelope skip misses a transition] -> Cache invalidates on every ADSR write,
  phase begin, and level change; fall back to the exact tick whenever the
  counter could cross the threshold or `env_next_sample` is unknown. Audio WAV
  hashes and SPU ROM tests gate this.
- [CD bulk rendering changes XA/CDDA phase or pause behavior] -> Drive the
  same per-frame state transitions in the same order; add multi-sector CDDA/XA
  differential tests and compare WAV hashes including end-of-track reports.
- [SPU DMA bulk copy crosses the 512 KiB wrap] -> Bound each chunk to the next
  wrap and verify randomized transfer sizes/addresses against the word helper.
- [SIMD decode arithmetic differs for shifts/filters] -> Keep exact scalar
  reference tests and random block coverage over all filters/shifts.
- [State layout stays AoS] -> Accept that cross-voice SIMD may not be a win;
  defer it unless the benchmark proves otherwise.

## Migration Plan

Land block-loop preparation and the synthetic SPU bench first, then envelope
skip and ADPCM improvements, then bulk CD audio and bulk SPU DMA. Each group is
independent and must pass identical audio hashes and existing SPU tests.

## Implementation notes

- Block driver: `spu_process_frames` hoists plain/mixed masks, main volumes,
  CD enable/volumes, and noise state across up to 64-frame chunks; stage writes
  are kept in a local cursor and flushed on the same 256-frame boundaries.
  Single-sample cycle-clock steps call the scalar `spu_sample_tick` unchanged.
- ADPCM: filter-0 SSE2 decode handles every 4-bit shift (signed multiply for
  shifts 0-12, exact arithmetic shift for shifts 13-15); scalar filter 1-4
  decode is unrolled to four samples per loop iteration. `voice_output`
  special-cases `advance == 0/1` and keeps the four history taps in locals.
- CD: `cdrom_cdda_render` batches frames through the same `cdrom_cdda_step`
  state machine; `SpuCdSource::frame_block` is installed by the machine and
  selected by the block driver. The CD debug schema was regenerated.
- Transfers: `spu_transfer_read_words`/`write_words` copy aligned contiguous
  runs inside each 512 KiB wrap with word-helper fallback; `dma_run_spu` uses
  them for contiguous RAM/mirror runs (falling back on wrap/misalignment/trace),
  and `spu_drain_fifo` copies queued halfwords through a small byte buffer once.
- Rejected experiments:
  - Voice-major plain frame loop with a local `SpuVoice` copy and mix arrays:
    regressed the synthetic plain/cd rates; reverted.
  - Scheduled per-chunk envelope next-step events with exact `env_counter`
    reconciliation: added scheduling/loop overhead and regressed the synthetic
    plain/mixed rates; reverted. The exact `voice_env_step` helper and simple
    counter tick remain.
  - Naive per-voice SSE2 Gaussian was already rejected by the archived SPU
    voice change and was not retried.

## Verification results

- Synthetic `slopstation_bench --path spu` (2000 x 735-frame chunks; hashes
  identical before/after): plain `6df9492791145cbb`, mixed
  `60127b1db386342f`, cd `bd9dc7a73ab059b7`.
- Paired 5-run medians (baseline binary vs final candidate): plain
  0.355 s -> 0.338 s (1.05x), mixed 0.425 s -> 0.410 s (1.04x), cd
  0.343 s -> 0.342 s (~1.00x; the synthetic callback is dominated by voice
  mixing, real host CD callbacks benefit from the bulk path).
- Crash 600-field `--path game --profile` SPU share stayed ~21% (no
  cycle-clock regression after single-sample dispatch was kept scalar).
- `ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure`:
  23/23 pass. GPU golden manifest: 19/19 pass.
- `slopstation_test_spu` cycle and host-clock audio captures: all six SHA-256
  hashes unchanged from baseline:
  cycle `7B201977...`, `1EEBEACA...`, `00AE0705...`; host
  `BDEA86BE...`, `EAD469FE...`, `6F0A88ED...`.
- Added differential tests: `test_spu_block_differential`,
  `test_spu_transfer_bulk`, `test_cdrom_cdda_render`.