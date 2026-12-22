# Proposal

## Why

In host-clock mode the windowed loop asked the frontend for the field's audio
deficit and advanced the SPU by that entire burst before guest code ran. Sound
effects that key a voice on and later key it off inside one guest field (for
example Crash Bandicoot's spin attack) had both pending writes applied at the
same sample tick. The key-off immediately released the newly keyed-on voice at
envelope level zero, losing the sound; depending on where the field boundary
fell, the same effect could instead start late or survive a whole field.

## What Changes

- Produce each field's requested host-clock frames in small CPU-progress chunks
  while the field runs instead of one burst before it.
- Advance the SPU without flushing the staging buffer between chunks, flush once
  at the field boundary, and publish the SPU interrupt level after each chunk.
- Expose the GPU cycles remaining in the current field so chunk frame counts
  stay proportional to guest progress; finish any remainder at the field end.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `platform/host-audio`: the queue deficit is still produced per field, but in
  CPU-progress chunks that preserve SPU register write order (KON/KOF timing)
  within a field.

## Impact

- `src/platform/session.cpp`: host-clock field audio pacing.
- `src/emulator/machine.cpp`, `src/emulator/machine.h`: chunked advance/flush
  API and SPU IRQ publication.
- `src/emulator/gpu.cpp`, `src/emulator/gpu.h`: expose current field cycles.
- Verified against Crash Bandicoot: the spin attack is silent in a synthetic
  host-clock reproduction before the fix and matches the cycle-clock capture's
  audible burst after it.
