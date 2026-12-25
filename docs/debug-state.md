# Debug state inspection

The debug state layer gives the LLDB and agent front-ends a shared, read-only
view of the emulator's plain-data state. It is not a save-state format and it
does not change emulation. State is copied on demand while the machine is
halted.

## Region map

State blocks are 64 KiB windows. The address is outside the PlayStation memory
map and the block contains a sanitized mirror: included fields are at their
normal `offsetof` positions, while host pointers, child views, and padding stay
zero.

| Address | Region | Contents |
| --- | --- | --- |
| `0xE0000000` | `machine` | Scheduler cursors, cycle counters, watch PCs, `io_regs` |
| `0xE0010000` | `bus` | Mirror settings, cache control, region table metadata |
| `0xE0020000` | `cpu` | GPRs, CP0, HI/LO/PC, delay/load state |
| `0xE0030000` | `gpu` | GPUSTAT, draw/display/transfer/scanline state |
| `0xE0040000` | `timers` | Three timer channels and flags |
| `0xE0050000` | `dma` | Seven channels, DPCR/DICR, pending/delay state |
| `0xE0060000` | `interrupts` | I_STAT/I_MASK and the CPU line |
| `0xE0070000` | `spu` | Registers, 24 voices, envelopes, noise, transfer |
| `0xE0080000` | `cdrom` | Bank/command/FIFOs, responses, timers, sector buffers |
| `0xE0090000` | `mdec` | Tables, control/status, depths |
| `0xE00A0000` | `sio0` | Both ports, pad and memory-card protocol state |
| `0xE00B0000` | `disc` | Active disc in the CD-ROM: tracks, files, title |
| `0xE00C0000` | `gte` | Data/control registers and MAC state |
| `0xE00D0000` | `cache` | Code-cache settings and counters |
| `0xF0000000` | `vram` | 1 MiB of GPU video memory |
| `0xF1000000` | `spu_ram` | 512 KiB of SPU sample RAM |
| `0xF2000000` | `card0` | 128 KiB memory-card image for port 0 |
| `0xF2020000` | `card1` | 128 KiB memory-card image for port 1 |
| `0xF3000000` | `mdec_in` | 256 KiB MDEC input buffer |
| `0xF4000000` | `mdec_out` | 1 MiB MDEC output buffer |

`machine`, `bus`, `cache`, `cpu`, `gpu`, `timers`, `dma`, `interrupts`, `spu`,
`cdrom`, `mdec`, `sio0`, `disc`, and `gte` are the state subsystems. The
remaining regions are the large buffers.

All regions are read-only through this API. Guest memory, I/O, VRAM, SPU RAM,
memory-card data, and the MDEC buffers keep their existing read/write memory
paths in the front-ends.

## Field paths

Field paths use dots and array indices:

```text
gpu.status
spu.voice[3].pitch_reg
timers.channel[0].mode
gte.sxy[1][1]
sio0.port[0].card.buffer[3]
cdrom.pending[0].cause
disc.tracks[1].start_lba
machine.io_regs[96]
```

A path may start at a subsystem (`gpu`) or a child field (`machine.cpu.pc`,
`cdrom.disc.track_count`). Array indices are decimal. A multi-dimensional
array uses one index per dimension.

`DebugFieldView` reports the path, subsystem, type, kind, category, exclusion
reason, absolute offset in the subsystem mirror, element size, count, and a
pointer to the value bytes. The pointer is valid until the next invalidation or
until the machine runs again.

```cpp
DebugFieldView view = {};
if (debug_state_get(state, "spu.voice[3].pitch_reg", &view)) {
    // view.data points at the 16-bit value in the sanitized mirror.
}
```

`debug_state_list` walks a struct or array with a depth and array limit:

```cpp
debug_state_list(state, "gpu", 1, DebugFieldCategory::Count, 0, visitor, ctx);
debug_state_list(state, "spu.voice", 2, DebugFieldCategory::Count, 2, visitor, ctx);
```

## Categories and exclusions

Every field is categorized as `guest`, `emulator`, `host`, or `excluded`.

- `guest`: emulated device state that a game can observe.
- `emulator`: cycle counters, scheduler cursors, code-cache internals, and
  other implementation state. A guest-only view omits these.
- `host`: presentation/debug options such as the bilinear filter.
- `excluded`: host pointers, function pointers, `FILE*`, arena pointers, strings
  and file mappings. The field is listed with a reason but its mirror bytes are
  zero.

Use `DebugFieldCategory::Count` as the filter to include everything. Every
non-excluded field is reachable; every pointer-like field is in the exclusion
manifest.

## Values and decoders

Raw values are always available. Status-heavy fields also carry a decoder id:

- GPUSTAT: DMA direction, DMA/VRAM ready, display enable, IRQ.
- Timer mode: GATF/GATM sync, reset/IRQ sources, repeat, level, external clock,
  and prescaler.
- DMA CHCR/DPCR/DICR: direction, step, sync mode, start/trigger, channel enables
  and flags.
- SPU control/status/ADSR: transfer mode, IRQ/reverb/noise, envelope fields.
- CD-ROM status/cause/mode, plus the decoded command name, pickup and spacing
  deadlines, and the drive-cause queue.
- SIO0 control, pad state and output (buttons, analog axes, mode, lock, and
  motor values), memory-card flag, plus the sticky controller request and the
  receive latch.

```cpp
debug_state_decode(view.decoder, raw_value, visitor, ctx);
```

Decoding is pure and does not touch device read handlers. The same is true of
all field reads: reading the CD or SPU state never consumes a FIFO entry.

## Snapshots and diffs

A snapshot copies the selected state blocks, not the large buffers. Four slots
are available per `DebugState`.

```cpp
u32 all = ((u32)1 << (u32)DebugSubsystem::Count) - 1u;
debug_state_snapshot_save(state, 0, all);
// run or step, then invalidate and save slot 1
debug_state_diff(debug_state_snapshot_get(state, 0),
                 debug_state_snapshot_get(state, 1), diff_visitor, ctx);
```

Snapshots carry the schema version and the generated build tag. Diffing
mismatched tags or masks fails instead of producing a misleading result.
Unchanged fields are omitted; changed scalar array elements are reported by
index.

## Invalidation

The mirror is built on demand and marked dirty by the caller after execution:

```cpp
machine_step(machine);
debug_state_invalidate(state);              // or one subsystem
```

Repeated reads with no execution in between return the cached mirror. Creating
a `DebugState` and reading fields do not advance the machine.

## Regenerating the schema

The checked-in `src/platform/debug_state_schema.inc` is generated from the device
structs with Clang's JSON AST:

```text
python tools/gen_debug_state.py
python tools/gen_debug_state.py --check
```

`--check` regenerates into a temporary file and fails when the committed table
is stale. A CMake developer target is available when Python and `clang++` are
on `PATH`:

```text
cmake --build --preset x64-windows-rel --target slopstation_debug_state_check
```

The normal build never runs the generator. Offsets describe the current build;
paths are intended to stay stable across builds.

## Verification

```text
cmake --build --preset x64-windows-rel --target slopstation_cli slopstation slopstation_test
ctest --test-dir out/build/x64-windows -R slopstation --output-on-failure
```

`slopstation_test` covers the region map, sanitized mirrors, register/array/nested
paths, categories, exclusions, decoders, snapshots, diffs, and passive reads.
The schema check covers generator completeness. Hardware behavior remains
validated by the existing BIOS/game/test ROM suites.

Hardware references: `ps1_docs/system/iomap.md`,
`ps1_docs/cpu/cpuspecifications.md`, `ps1_docs/gpu/status-register.md`,
`ps1_docs/system/timers.md`, `ps1_docs/spu/soundprocessingunitspu.md`,
`ps1_docs/cdr/`, `ps1_docs/cpu/mdec/`, and `ps1_docs/sio/`.
