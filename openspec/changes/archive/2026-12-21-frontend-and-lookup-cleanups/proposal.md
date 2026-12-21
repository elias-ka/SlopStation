# Proposal

## Why

Follow-up audit items for the frontend, block lookup memory, and small startup
cleanups:

- The frontend converts each field into a worker-private `rgba` buffer, copies
  it to the published `frame` under the mutex, then copies row-by-row into the
  SDL texture while holding the mutex.
- `frontend->rgba` and `frontend->frame` are both full 1024x512 u32 buffers
  (2 MiB each), and the present path cannot use a single contiguous copy when
  the texture pitch is already packed.
- `frontend_audio_push` queries `SDL_GetAudioStreamQueued` twice per push and
  `frontend_audio_wanted` queries it again after trimming.
- The block cache allocates a 32 KiB slot table for every 64 KiB code page that
  ever held one block, keeps it forever, and reserves a 192 KiB page-pointer
  LUT over the full 512 MiB address space.
- `machine_add_watch_pc` rebuilds the watch hash after every one of the initial
  watch PCs.
- The `interrupts_update_cpu` comment still says it runs on every instruction.

## What Changes

- Remove `Frontend::rgba` and convert directly into `frame` under
  `frame_mutex`, leaving the existing presenter-driven texture upload.
- Use one contiguous texture upload copy when `pitch == frame_width * 4`.
- Make `frontend_audio_trim` return the discarded frame count and derive post-push
  and post-trim queue depths from the pre-query count plus known pushes/trims.
- Replace 64 KiB page slot LUTs with 4 KiB chunk LUTs (1024 u16 slots, 2 KiB)
  indexed by a compact 15360-entry cacheable-chunk LUT, and recycle empty chunk
  arrays through a free list when their last resident block is unlinked.
- Add the machine watch PCs with a non-rebuilding helper in `machine_create`,
  then build the watch hash once.
- Update the stale interrupt comment.

## Capabilities

None; behavior is unchanged.

## Impact

- `src/app/frontend_sdl.cpp`
- `src/emulator/block_cache.h`, `src/emulator/block_cache.cpp`
- `src/emulator/machine.cpp`, `src/emulator/interrupts.cpp`
- `src/platform/debug_state_schema.inc` regenerated for the new excluded
  `CodeCache::free_chunk` pointer.
- No new dependencies, heap allocation, exceptions, or RTTI.
