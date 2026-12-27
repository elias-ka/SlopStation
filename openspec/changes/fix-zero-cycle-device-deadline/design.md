# Design

The scheduler's due-device pass can run when `now == last_cycle` for a device.
That is legitimate for zero-cycle device events: MDEC-out DMA sets
`mdec_wait_cycles = 0` when leftover cycles cover the recheck, and MDEC
decoding reports zero cycles when `decode_cycles >= MDEC_MB_CYCLES`. The sync
helpers previously returned on `now <= last_cycle`, leaving those events due
forever; `machine_run` then recomputed the same clamped deadline and spun
without advancing cycles.

`machine_sync_dma` now accepts equal cycles, calls `dma_tick(machine, 0)`
whenever a DMA event is pending, and marks the deadline dirty. `dma_tick(0)`
already makes progress for every zero-delay state (clears/re-arms MDEC waits,
finishes a zero-delay transfer, or delivers a due IRQ). `machine_sync_mdec`
likewise steps `mdec_step(&mdec, 0)`, whose drain loop runs while
`decode_cycles >= MDEC_MB_CYCLES`, and marks the MDEC deadline dirty while
decoding. Non-decoding idle syncs still avoid redundant dirty marking.
