# Agent debugging with slopstation_dbg

`slopstation_dbg` gives scripts and LLM agents a deterministic JSON interface to a
running slopstation instance. It is separate from the LLDB endpoint: use
`--debug-server` for LLDB and `--debug-json` for agents, never both in one run.
See [debugging.md](debugging.md) for LLDB.

The agent endpoint is opt-in, binds to `127.0.0.1` by default, accepts one
client at a time, and keeps the machine halted between commands. Every request
is one line; every response is one JSON object on one line.

## Build and launch

```powershell
cmake --build --preset x64-windows-rel --target slopstation_cli slopstation_dbg
```

Start a headless target with the endpoint on an ephemeral port:

```powershell
$slopstation = ".\out\build\x64-windows\bin\slopstation_cli.exe"
$dbg = ".\out\build\x64-windows\bin\slopstation_dbg.exe"

$proc = Start-Process -FilePath $slopstation -ArgumentList `
  '--exe','roms/tests/bin/cpu/cop.exe',`
  '--debug-json','0','--debug-wait','--break-at-entry' `
  -RedirectStandardOutput "$env:TEMP\slopstation-agent.log" -PassThru
Start-Sleep -Milliseconds 800
$ready = Select-String -Path "$env:TEMP\slopstation-agent.log" -Pattern 'debug-ready'
$port = [int][regex]::Match($ready.Line, '"port":(\d+)').Groups[1].Value
$ready.Line
```

The ready line is emitted after the socket starts listening:

```json
{"event":"debug-ready","transport":"json","port":54118}
```

Use a fixed port (`--debug-json 12345`) when the caller knows it. Use
`--debug-wait` to hold the machine until the first agent connects.
`--break-at-entry` stops at the loaded PS-EXE entry; without it the first
connection halts at the current instruction.

`Start-Process` is only for background launching. For a one-shot command on a
fixed port:

```powershell
& $dbg --connect 127.0.0.1:12345 --json state
```

Every response is JSON whether or not `--json` is present; the flag exists so
scripts can make the intent explicit. Console diagnostics from the emulator go
to its own stderr or log, never into the client's response stream.

## CLI contract

```text
slopstation_dbg --connect [ADDR:]PORT [--json] COMMAND [ARGS...]
slopstation_dbg help --json
slopstation_dbg schema
```

Exit codes:

| Code | Meaning |
| --- | --- |
| 0 | The server returned `ok: true`. |
| 1 | The server returned `ok: false`; the JSON body names the error. |
| 2 | Bad local arguments, connection failure, or a client read timeout. |

`--connect` defaults the host to `127.0.0.1` when only a port is given.
`slopstation_dbg help --json` and `slopstation_dbg schema` work without a server.

## Protocol version and envelopes

Every response has `ok` and `proto`; the current protocol is `1`.

Success:

```json
{"ok":true,"proto":1,"halted":true,"pc":"0x80011BF8","cycles":0,
 "frame":0,"scanline":0,"gpu_status":"0x14802000",
 "irq":{"stat":"0x00000000","mask":"0x00000000"}}
```

Failure:

```json
{"ok":false,"proto":1,"error":{"code":"address_unmapped",
 "message":"read failed for that address","hint":""}}
```

Run/step replies use a fixed `stop.reason` vocabulary:

`breakpoint`, `step`, `cycle_limit`, `frame_limit`, `timeout`, `interrupt`,
`detached`, `error`.

```json
{"ok":true,"proto":1,"stop":{"reason":"breakpoint","pc":"0x80011C18",
 "cycles_run":8,"frames":0,"breakpoint":2}}
```

Addresses and register values are strings such as `"0x80011BF8"`; counters are
JSON numbers. Byte strings are lowercase hex without separators. Paths in file
responses are JSON-escaped and still usable by the shell that asked for them.

Ask the server for the live contract:

```powershell
& $dbg --connect 127.0.0.1:12345 --json help
& $dbg --connect 127.0.0.1:12345 --json schema
```

`help` returns `{name, usage, example}` for every command. `schema` describes
every response family, the stop reasons, the error codes, and the limits.

## Run control

`step`, `run`, and `run-to` are bounded. The machine is halted when the command
returns, and the reply always carries a stop reason.

```powershell
& $dbg --connect 127.0.0.1:12345 --json step 1
& $dbg --connect 127.0.0.1:12345 --json run --max-cycles 1000000 --timeout-ms 2000
& $dbg --connect 127.0.0.1:12345 --json run-to 0x80011C18 --max-cycles 1000000
& $dbg --connect 127.0.0.1:12345 --json run --max-frames 1 --timeout-ms 2000
```

Defaults are 10,000,000 cycles and a 2,000 ms host timeout. `--max-frames 0`
disables the frame limit. `run-to` stops with `reason: "breakpoint"` whether it
reached the address or a user breakpoint stopped it first.

A client disconnect during a run halts the machine at the next instruction. A
second connection while one client is attached is closed; the first session
continues.

## Breakpoints

```powershell
& $dbg --connect 127.0.0.1:12345 --json bp add 0x80011C18
& $dbg --connect 127.0.0.1:12345 --json bp list
& $dbg --connect 127.0.0.1:12345 --json bp del 2
```

Each breakpoint has a stable `id`, an `addr`, an `enabled` flag, and a `hits`
counter. A breakpoint stop names the identifier. `--break-at-entry` creates an
entry breakpoint, so the first `bp add` normally returns id 2.

## State and registers

```powershell
& $dbg --connect 127.0.0.1:12345 --json state
& $dbg --connect 127.0.0.1:12345 --json regs
& $dbg --connect 127.0.0.1:12345 --json regs --full
& $dbg --connect 127.0.0.1:12345 --json state --subsystem spu
```

`state` is the compact view: halt state, PC, cycles, frame, scanline, GPUSTAT,
and interrupt status/mask. `state --subsystem PATH` is a shallow field view.

`regs` returns ABI names (`sp`, `ra`, `a0`, `v0`, ...), numeric aliases (`r29`,
`r31`, ...), a raw `gpr` array, and CP0. `--full` adds all 32 GTE data and
control registers.

## Memory

Inline reads are limited to 4096 bytes; larger reads must go to a file.

```powershell
& $dbg --connect 127.0.0.1:12345 --json read 0x80010000 64
& $dbg --connect 127.0.0.1:12345 --json read 0x80000000 65536 --file "$env:TEMP\ram.bin"
& $dbg --connect 127.0.0.1:12345 --json write 0x80010000 DEADBEEF
& $dbg --connect 127.0.0.1:12345 --json read 0x80010000 4
```

The last read returns `"data":"deadbeef"`. Reads use the guest's access width,
so aligned 4-byte reads reach 32-bit device registers correctly. A read from
the I/O page (for example `0x1F801810`) carries
`"warning":"io read has side effects"`.

State blocks (`0xE...`) are read-only. Buffer regions are writable:
`vram` (`0xF0000000`), `spu_ram` (`0xF1000000`), `card0`/`card1`
(`0xF2000000`/`0xF2020000`), `mdec_in` (`0xF3000000`), and `mdec_out`
(`0xF4000000`).

## Fields

`fields` walks the shared debug-state schema. It returns each field's path,
offset within the subsystem mirror, element size, count, category, kind, raw
value, and decoded status bits where a decoder exists.

```powershell
& $dbg --connect 127.0.0.1:12345 --json fields gpu.status
& $dbg --connect 127.0.0.1:12345 --json fields gpu --depth 1
& $dbg --connect 127.0.0.1:12345 --json fields spu.voice[3] --depth 2
& $dbg --connect 127.0.0.1:12345 --json fields spu.voice --depth 2 --limit 2
& $dbg --connect 127.0.0.1:12345 --json fields gpu --category guest
& $dbg --connect 127.0.0.1:12345 --json fields spu --category excluded
```

Categories:

| Category | Contents |
| --- | --- |
| `guest` | State the PS1 software owns: registers, FIFOs, counters, flags. |
| `emulator` | Host-side scheduling and cache bookkeeping. |
| `host` | Host configuration such as filtering. |
| `excluded` | Pointers, callbacks, and file handles, with a `reason`. |
| any | Omit `--category` to include every category. |

Array-of-struct fields expand when depth and `--limit` allow it. The default
limit is 32 elements, but a response is capped at 16,384 bytes; walking a large
array at depth 2 can exceed that and returns `response_too_large`, which asks
you to reduce `--limit` or depth. `fields timers --depth 2` lists each channel's
counter, mode, target, and interrupt flags; `fields spu.voice[3].env_level`
addresses one leaf directly.

State-block writes through `write` are rejected and leave the mirror unchanged.
Change live guest state through the front-end paths instead (`write` to RAM or
one of the buffer regions).

## Subsystem summaries

These commands are shorthand for a useful depth over the same schema:

```powershell
& $dbg --connect 127.0.0.1:12345 --json machine
& $dbg --connect 127.0.0.1:12345 --json cpu
& $dbg --connect 127.0.0.1:12345 --json bus
& $dbg --connect 127.0.0.1:12345 --json cache
& $dbg --connect 127.0.0.1:12345 --json gpu
& $dbg --connect 127.0.0.1:12345 --json timers
& $dbg --connect 127.0.0.1:12345 --json dma
& $dbg --connect 127.0.0.1:12345 --json irq
& $dbg --connect 127.0.0.1:12345 --json spu
& $dbg --connect 127.0.0.1:12345 --json cd
& $dbg --connect 127.0.0.1:12345 --json cdrom
& $dbg --connect 127.0.0.1:12345 --json mdec
& $dbg --connect 127.0.0.1:12345 --json sio0
& $dbg --connect 127.0.0.1:12345 --json pad
& $dbg --connect 127.0.0.1:12345 --json memcard
& $dbg --connect 127.0.0.1:12345 --json disc
& $dbg --connect 127.0.0.1:12345 --json gte
```

`gpu` includes GPUSTAT decoding plus the display and draw areas. `timers`
expands all three channels. `dma` expands all seven channels. `spu` appends a
compact `voices` array with pitch, start address, ADSR registers, envelope
level and phase, playing state, and pending key on/off for all 24 voices.
`pad` and `memcard` expand both SIO0 ports. Summaries are read-only.

## Snapshots and diffs

Snapshots use four named slots and cover every subsystem.

```powershell
& $dbg --connect 127.0.0.1:12345 --json snapshot save before
& $dbg --connect 127.0.0.1:12345 --json step 1
& $dbg --connect 127.0.0.1:12345 --json snapshot save after
& $dbg --connect 127.0.0.1:12345 --json diff before after
& $dbg --connect 127.0.0.1:12345 --json snapshot list
& $dbg --connect 127.0.0.1:12345 --json snapshot drop before
```

A diff lists only changed fields, with `path`, `offset`, `size`, and the first
eight changed bytes as `before`/`after` hex. A fifth distinct name returns
`snapshot_limit`; drop one first. Snapshots with different schema or build tags
are rejected with `snapshot_mismatch`.

## Disassembly

```powershell
& $dbg --connect 127.0.0.1:12345 --json disas
& $dbg --connect 127.0.0.1:12345 --json disas 0x80011BF8 8
```

The response contains `pc`, raw `word`, and `text` for each instruction. The
count is capped at 64. `disas` with no address starts at the current PC and
works without an LLDB MIPS disassembler. `move`, `li`, `nop`, and absolute
branch targets are printed in their readable forms; unknown encodings print as
`.word`.

## VRAM and screenshots

```powershell
& $dbg --connect 127.0.0.1:12345 --json vram hash
& $dbg --connect 127.0.0.1:12345 --json vram rect 0 0 16 16
& $dbg --connect 127.0.0.1:12345 --json vram dump "$env:TEMP\vram.bin"
& $dbg --connect 127.0.0.1:12345 --json screenshot --file "$env:TEMP\shot.png"
```

`vram hash` is FNV-1a over the 1 MiB little-endian VRAM. `vram rect` is bounded
to 2048 pixels so the response fits the 16 KiB limit, and returns decimal 16-bit
pixels. `vram dump` writes exactly
1,048,576 bytes. `screenshot` writes the current display area as a PNG using the
emulator's scanout conversion and reports its dimensions.

Display output is black while GP1 display is disabled, so identical screenshots
before and after a VRAM write are expected until the guest enables display.
For a quick visual check, enable display and draw a pixel:

```powershell
& $dbg --connect 127.0.0.1:12345 --json write 0x1F801814 00000003
& $dbg --connect 127.0.0.1:12345 --json write 0xF0000000 FFFF
& $dbg --connect 127.0.0.1:12345 --json screenshot --file "$env:TEMP\shot.png"
```

## Trace

Both traces are bounded rings of 128 entries.

```powershell
& $dbg --connect 127.0.0.1:12345 --json trace last-pcs 64
& $dbg --connect 127.0.0.1:12345 --json trace device
& $dbg --connect 127.0.0.1:12345 --json trace device --region gpu
& $dbg --connect 127.0.0.1:12345 --json trace device --region timer
& $dbg --connect 127.0.0.1:12345 --json trace device --region irq --limit 24
```

`last-pcs` returns the most recent executed addresses in execution order, the
returned `count`, and whether older entries were dropped. Device entries carry
the accessing `pc`, `cycle`, `region`, register `offset`, `write` flag, and
`value`. Regions are `cd`, `sio`, `sio1`, `timer`, `irq`, `spu`, `mdec`, `dma`,
`io`,
and `gpu`. `--limit N` caps the returned entries at `N` (maximum 128), which
keeps a filtered trace inside the 16 KiB response limit.

## Cookbook

### The guest is stalled

1. `state` and `regs` show whether the PC is in RAM, BIOS, or scratchpad.
2. `trace last-pcs 32` shows the loop. `disas` at the current PC names it.
3. `fields timers --depth 2` and `irq` show whether the guest is waiting on a
   timer or VBlank that the emulator did not raise.
4. `run --max-cycles 100000 --timeout-ms 1000` bounds the next observation.

### Rendering looks wrong

1. `gpu` reports the display and draw areas, GPUSTAT decoding, mask state, and
   DMA direction.
2. `vram hash` before and after one frame tells you whether drawing happened.
3. `vram rect X Y W H` checks a small region; `vram dump` reads the full
   picture for host-side comparison.
4. `screenshot --file` shows the scanout result. Compare it with the VRAM
   rectangle to separate draw bugs from display-area bugs.
5. `trace device --region gpu` shows the last GP0/GP1 accesses and their PC.

### A register or field looks wrong

1. `regs --full` covers GPR, CP0, and GTE.
2. `fields <path>` gets the exact mirror offset and decoder output.
3. `fields <path> --category excluded` explains any missing host pointer.
4. Query the same path through LLDB monitor `fields <path>` to confirm both
   front-ends read the same state.

### Breakpoint investigation

1. `bp add 0xADDR`, then `run --max-cycles N --timeout-ms T`.
2. The stop names the breakpoint id and reports `cycles_run`.
3. `regs`, `disas`, and `fields` inspect the exact halt point.
4. `bp del ID` resumes past it; `snapshot save`/`diff` compares before and
   after one step.

### Audio investigation

1. `spu` lists control, status, transfer state, and per-voice pitch, ADSR, and
   envelope level.
2. `fields spu.voice[3].env_level` and adjacent paths inspect one voice in
   detail.
3. `spu_ram` is readable and writable at `0xF1000000` when the transfer path
   needs checking.

### Disc and controller investigation

1. `disc` and `cdrom` show disc metadata, command/result buffers, ATV, mode,
   status, and `position_lba`.
2. A stalled command: `fields cdrom` shows `command` (decoded name), `busy`,
   `command_timer`, `command_pickup`, `cause`, `drive_pending_count`, and
   `interrupt_spacing`. `read 0x1F801800 1` reads `HSTS` in the same state.
3. `trace device --region cd --limit 32` shows the most recent register
   accesses and their PCs.
4. `pad` shows both ports, buttons, phase, and ACK state.
5. `memcard` shows both card protocol states and directory data.
6. A stalled pad or card packet: `fields sio0` shows `irq`, `ack`,
   `rx_pending`, `rx`, and `irq_wait_cycles`. The live register view is
   `read 0x1F801044 2` (`STAT`: RX ready, `/ACK`, IRQ).

### The BIOS card/pad init loop

The shell waits in the routine at `0xBFC09144` for one word in
`0xA001B9D0..0xA001B9E0` to become `1`. A pad that never answers leaves the
loop spinning, and the game later draws "PLEASE INSERT A STANDARD SONY
PLAYSTATION CONTROLLER".

1. `bp add 0xBFC09144`, then `run --max-cycles 600000000 --max-frames 1000`.
2. `read 0xA001B9D0 24` — the scan table; a `1` releases the loop.
3. `fields sio0` — `irq_wait_cycles` counts down from about 1500 after an
   acknowledged byte; `irq` stays set until `CTRL.4`.
4. `bp add 0x80004950` — the BIOS pad-probe timeout. If it hits, the controller
   request arrived too early and was cleared by the stale acknowledge, or the
   pad never replied.


## Limits

| Limit | Value |
| --- | --- |
| Inline read | 4096 bytes |
| File read per request | 1,048,576 bytes |
| Disassembly | 64 instructions |
| VRAM rectangle | 2048 pixels |
| Trace ring | 128 entries |
| Named snapshots | 4 |
| Agent clients | 1 |

## Cross-checking with LLDB

Run the target once with `--debug-server 0 --debug-wait --break-at-entry` and
once with `--debug-json 0 --debug-wait --break-at-entry`. At the same entry
point the agent and LLDB report the same PC, GPRs, memory bytes, GPUSTAT, timer
counters, interrupt state, and field offsets/values. For example:

```text
(lldb) register read pc r29 r30
   pc = 0x80011bf8
  r29 = 0x801ffff0
  r30 = 0x801ffff0
(lldb) process plugin packet monitor "fields gpu.status"
 gpu.status offset=8 size=4 value=0x14802000 ...
```

The agent returns the same `pc`, `sp`, `fp`, and `gpu.status` values. Use this
when a field looks suspicious in one front-end.
