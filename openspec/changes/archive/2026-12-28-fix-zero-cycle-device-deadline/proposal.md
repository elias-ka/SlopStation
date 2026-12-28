# Proposal

## Why

Castlevania: Symphony of the Night stalls after boot when a deferred MDEC-out
DMA retry is armed with a zero-cycle delay. The scheduler selects the current
cycle as the DMA deadline, but `machine_sync_dma` early-returns because no
cycles elapsed, so the due event never advances and `machine_run` spins in
place. MDEC macroblock deadlines have the same zero-cycle case in
`machine_sync_mdec`.

## What Changes

- Let `machine_sync_dma` process a pending zero-cycle deadline at the current
  cycle (`dma_tick(0)`), so MDEC-out rechecks and zero-delay completion/IRQ
  events make progress.
- Let `machine_sync_mdec` step a due macroblock at zero elapsed cycles and mark
  the MDEC deadline dirty while decoding.
- Add regression coverage for both zero-cycle deadline cases.

Out of scope: changing device timing constants or DMA/MDEC transfer semantics.

## Capabilities

### New Capabilities

- (none)

### Modified Capabilities

- `emulator/machine`: scheduled runs service zero-cycle device deadlines at the
  current cycle.

## Impact

- `src/emulator/machine.cpp`
- `src/tests/test_scheduled.cpp`
