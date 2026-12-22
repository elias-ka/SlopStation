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
