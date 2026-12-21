# Design

## Context

See `proposal.md` - Why. These are independent low-risk cleanups preserving all
observable emulator and debug-state behavior.

## Decisions

### D1 - Single frontend frame buffer

`frontend_capture` locks `frame_mutex` and writes `gpu_display_row` output
directly into `frame` with row stride `area.width`, then records dimensions and
sets `has_frame` before unlocking. The worker holds the lock only for the
conversion; the presenter still takes the same lock to upload the newest frame.
`frontend_present` copies the whole frame in one `mem_copy` when `pitch` equals
the packed row byte width, otherwise per row. The maximum GPU display area is
1024x512, so the existing `GPU_VRAM_PIXELS` allocation remains sufficient.

### D2 - Audio queue accounting

`frontend_audio_trim` now returns the number of frames actually discarded from
SDL. `frontend_audio_push` queries the queue once, subtracts discarded frames,
pushes, adds the pushed frame count, and updates the stats from that value.
`frontend_audio_wanted` subtracts the trim result instead of re-querying.

### D3 - 4 KiB chunk block LUTs

The cacheable guest address space is three aliases over a 16 MiB RAM mirror
range and a 4 MiB BIOS mirror range. `block_chunk_index` maps that to 3 x
(4096 + 1024) = 15360 possible chunks; non-cacheable addresses return false.
Each used 4 KiB chunk lazily allocates 1024 `u16` slots (2 KiB) from the arena.
Eviction clears the exact PC slot; if the chunk has no remaining resident
slots it clears the LUT entry and pushes the array onto `CodeCache::free_chunk`
(storing the next pointer in the array's first bytes). Allocation pops the free
list and reinitializes the 1024 slots to `BLOCK_NO_INDEX`. Exact slot lookup and
all block-cache generation semantics are unchanged.

### D4 - Watch hash and comment

`machine_watch_append` performs the duplicate/capacity check and append without
hashing. `machine_create` appends the 11 startup watch PCs and builds the hash
once; `machine_add_watch_pc` still rebuilds on a new external PC. The interrupt
comment now describes the scheduled path's device-boundary calls.
