# Design

## Context

See `proposal.md` - Why. These are independent, low-risk cleanups with no
intended observable behavior change; the scheduled-vs-precise scheduler and the
emulated device models are unchanged.

## Decisions

### D1 - Direct VBlank edge distance

`gpu_in_vblank_at` places VBlank outside the active display range `Y1..Y2`
after clamping `Y2` to `field_lines - 1`. A false->true VBlank transition
therefore occurs on entering scanline `Y2` when the range is active, with two
edge cases: `Y1 == Y2` has no VBlank, and `Y2 == 0` with `Y1 >= field_lines` is
always in VBlank. The distance from the current scanline to that edge is
computed modularly, treated as a full field when already at the edge, and
clamped to the field wrap so the result matches the previous scan loop (which
only searched up to the wrap and fell back to the wrap distance otherwise).

### D2 - BIOS-only cost patch

BIOS mirror pages never overlap RAM or I/O cost pages. Factor the BIOS mapping
into `bus_map_bios_costs` and call it from both `bus_rebuild_costs` and
`bus_set_bios_cycles`, so a cycle change writes only the BIOS entries and keeps
the full clear/rebuild for mapping changes.

### D3 - SPU idle gating

Noise voices are selected by `non`, mirrored into `noise_mask`. Clocking the
LFSR only while `noise_mask != 0` avoids per-sample work for digital-only
sessions; when noise is enabled its sequence starts from the reset LFSR state.
`machine_create` binds `spu.cd_source` only when the configured disc is
present, because an absent disc has no CD-DA/XA state to advance.

### D4 - Explicit initialization instead of double zeroing

- `bus_init` can use `push_array_no_zero` for the page and cost tables because
  `bus_reset` immediately rebuilds them with `mem_zero`.
- `code_cache_init` uses `push_array_no_zero` for the block array and page LUT;
  each block initializes `flags`, `page_next`, and `jit_span_rx` (the only field
  read before `code_cache_build` writes it), and the page LUT/bitmap are
  explicitly zeroed once.
- `machine_create` allocates VRAM and SPU RAM without zeroing because
  `gpu_init`/`spu_init` reset them immediately.

### D5 - Debug region buffer identity

Add `DebugBuffer` to `DebugRegionInfo` (default `None`) so buffer regions carry
their identity instead of relying on magic base addresses. Expose
`debug_state_region_buffer` returning mutable backing storage (or null when
absent); reads substitute `card_fallback` for absent memory cards while the
debug server's write path rejects absent backing as before.

### D6 - Comment accuracy

Update the `MACHINE_DEVICE_BATCH_CYCLES` comment to cite the archived
`2026-11-19-fast-core` design and describe the current precise-path timer batch
and trace sampling role at 768 cycles.

## Risks / Trade-offs

- O(1) deadline must match the scan for unusual Y1/Y2 values; tests cover
  default, wrapped, Y2=0, always-VBlank, mid-field, and late-field cases.
- Skipping noise LFSR clocking while no voice uses noise changes the pseudo-noise
  phase if a game enables noise only after long digital playback; this is not a
  guest-visible architectural register and is acceptable for the current
  high-level model.
- Early blocks now rely on explicit field initialization; `code_cache_build`
  continues to initialize all remaining fields before a block is inserted.
- `DebugRegionInfo` grows by one byte; `debug_state_region_count` and region
  bases are unchanged.
