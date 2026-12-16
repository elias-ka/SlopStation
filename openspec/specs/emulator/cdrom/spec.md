# emulator/cdrom Specification

## Purpose

Emulates the CD-ROM decoder's host interface and the drive's command, response,
and sector-delivery behavior so software can initialize the drive, read its
table of contents, seek, and transfer sectors into RAM.

## Requirements

### Requirement: The host interface is banked at 0x1F801800

The controller SHALL expose four register banks at `0x1F801800` through
`0x1F801803`, selected by the low two bits written to `0x1F801800`. Reading
`0x1F801800` SHALL return the current bank in bits 0 and 1. A 32-bit read of
`0x1F801800` SHALL return the status byte in all four lanes. `HINTSTS` and
`HINTMSK` SHALL read bits 5 through 7 as one.

#### Scenario: Bank switch

- **WHEN** software writes 1 to `0x1F801800` and reads `0x1F801803`
- **THEN** the read returns `HINTSTS` rather than `HINTMSK`

#### Scenario: Word read of the status register

- **WHEN** software performs a 32-bit read of `0x1F801800`
- **THEN** all four bytes equal the status byte

#### Scenario: Reserved interrupt bits

- **WHEN** software reads `HINTSTS` or `HINTMSK`
- **THEN** bits 5 through 7 read one

### Requirement: Status flags report FIFO and transfer state

`HSTS` SHALL report whether the parameter FIFO is empty and ready, whether the
result FIFO holds a byte, whether a data transfer is requested, and whether a
command is busy. `RESULT` reads SHALL return queued response bytes, pad with
zero to 16 bytes, and then repeat the same 16 bytes until a new response
arrives. A 32-bit `RDDATA` read SHALL return four successive
sector bytes, least significant first.

#### Scenario: Parameter FIFO state

- **WHEN** software writes two parameter bytes and then executes a command
- **THEN** the parameter-empty flag is clear before pickup and set after the command consumes the FIFO

#### Scenario: Result ready

- **WHEN** a command has posted its response
- **THEN** the result-ready flag is set until the last response byte is read

#### Scenario: Word read of the data port

- **WHEN** software performs a 32-bit read of `0x1F801802` with four bytes pending
- **THEN** the value contains those four bytes in increasing address order

### Requirement: A command is held while an interrupt cause is visible

Writing a command byte SHALL set `BUSYSTS` and latch the command. The
controller SHALL execute it only when no cause is visible in `HINTSTS`.
Execution SHALL consume the parameter FIFO, fill the result FIFO, clear
`BUSYSTS`, and post an acknowledge or error cause. A command written while a
cause is visible SHALL run after that cause is cleared rather than being lost.

#### Scenario: Nop acknowledges

- **WHEN** software writes command `01h` (Nop)
- **THEN** the controller clears `BUSYSTS` and posts the acknowledge cause with the status byte

#### Scenario: Command waits for the previous cause

- **WHEN** a cause is visible and software writes another command
- **THEN** the second command executes only after software clears the first cause

#### Scenario: Unsupported command

- **WHEN** software writes a command the controller does not implement
- **THEN** the controller posts the error cause with status `01h` and error byte `40h`

### Requirement: Interrupt causes are delivered in order

The controller SHALL report one cause at a time in `HINTSTS` bits 0 through 2
and SHALL queue later causes until the visible one is cleared through
`HCLRCTL`. Clearing the visible cause SHALL promote the next queued cause.
Interrupt source 2 SHALL be asserted exactly while `(HINTSTS & HINTMSK)` is
nonzero.

#### Scenario: Acknowledge then complete

- **WHEN** a command produces an acknowledge and a completion
- **THEN** the acknowledge is visible first and the completion becomes visible only after `HCLRCTL` clears the acknowledge

#### Scenario: Masked cause does not interrupt

- **WHEN** a cause is visible but its `HINTMSK` bit is clear
- **THEN** `HINTSTS` shows the cause and interrupt source 2 is not asserted

#### Scenario: Clearing the cause releases the line

- **WHEN** software clears the last enabled cause through `HCLRCTL`
- **THEN** interrupt source 2 deasserts

#### Scenario: Partial clear leaves the remaining bits

- **WHEN** the visible acknowledge value `03h` is cleared with only `HCLRCTL` bit 0
- **THEN** `HINTSTS` bits 0 through 2 read `02h` until the remaining bits are cleared

### Requirement: Table-of-contents commands report the disc layout

`GetTN` SHALL return the first and last track numbers in BCD. `GetTD` SHALL
return the start of the requested track, or the lead-out for parameter `00h`,
truncated to whole seconds and expressed in BCD. A track outside the table
SHALL return the invalid-parameter error.

#### Scenario: Track range

- **WHEN** software sends `GetTN` with a fourteen-track disc
- **THEN** the response is status, `01h`, and `14h`

#### Scenario: Track start

- **WHEN** software sends `GetTD` for track 2
- **THEN** the response is status, minutes, and seconds of that track's INDEX 01, truncated to the second

#### Scenario: Lead-out

- **WHEN** software sends `GetTD` with parameter `00h`
- **THEN** the response reports the start of the lead-out

#### Scenario: Missing track

- **WHEN** software requests a track number larger than the last track
- **THEN** the controller posts the error cause with error byte `10h`

### Requirement: Location commands report the position and sector header

`GetlocL` SHALL return the current data sector's header and subheader, or the
invalid-data error. `GetlocP` SHALL return BCD track, index, relative MSF, and
absolute MSF for the newest decoded sector. `GetlocL` SHALL report the target
after a read acknowledge and fail with `80h` when spun down or during an
explicit seek; `GetlocP` SHALL fail only when spun down.

#### Scenario: After a seek into a data track

- **WHEN** software seeks into track 1 and sends `GetlocL`
- **THEN** the response contains that sector's minute, second, frame, mode, and subheader bytes

#### Scenario: Audio position

- **WHEN** the current position is inside an audio track and software sends `GetlocP`
- **THEN** the response contains the audio track number and both relative and absolute MSF

#### Scenario: No data sector

- **WHEN** software sends `GetlocL` while no data sector is current
- **THEN** the controller posts the error cause with error byte `80h`

#### Scenario: GetlocL after the read acknowledge

- **WHEN** software sends `GetlocL` after `ReadN` acknowledges but before the first sector cause
- **THEN** the response describes the target sector instead of returning an error

#### Scenario: Location while spun down

- **WHEN** the drive motor is off and software sends `GetlocP`
- **THEN** the controller posts the error cause with error byte `80h`

### Requirement: Seek commands complete at the target position

`Setloc` SHALL store a target position without moving the head. `SeekL` and
`SeekP` SHALL acknowledge, report seeking in the status byte while in progress,
and complete after an emulated delay with the position at the target and the
seeking bit clear. A target at or beyond the lead-out SHALL report a seek error.

#### Scenario: Seek completes

- **WHEN** software sends `Setloc` and `SeekL` for a position inside the disc
- **THEN** the acknowledge reports seeking and the completion reports the new status with seeking clear

#### Scenario: Seek past the lead-out

- **WHEN** software seeks to a position beyond the last sector
- **THEN** the controller posts the error cause with the seek-error status

### Requirement: Read commands seek before delivering sectors

`ReadN` and `ReadS` SHALL acknowledge with the seeking bit and complete an
implicit seek to a pending `Setloc` target without posting a separate completion
cause. Without a pending `Setloc`, the command SHALL continue from the current
position, or from the pause point after a `Pause`. The status byte SHALL report
seeking during the seek and reading once delivery begins.

#### Scenario: Implicit seek

- **WHEN** software sends `ReadN` after `Setloc`
- **THEN** the acknowledge reports seeking and the first data-ready follows the seek without a completion cause

#### Scenario: Reading status

- **WHEN** the implicit seek has completed
- **THEN** the status byte reports reading

#### Scenario: Read continues without Setloc

- **WHEN** software sends `ReadN` again without a new `Setloc`
- **THEN** delivery continues from the current position instead of re-seeking to the previous target

#### Scenario: Read resumes after Pause

- **WHEN** software sends `ReadN` after `Pause` and no new `Setloc`
- **THEN** delivery resumes from the pause point

### Requirement: Read commands deliver sectors at the disc rate

After the implicit seek the controller SHALL decode one sector per sector period
and advance the position. The period SHALL be 451584 cycles at single speed and
half that at double speed. When a data-ready cause is still visible, sectors
decoded in between SHALL be skipped so the newest sector is delivered. Reaching
the lead-out SHALL post the end cause once.

#### Scenario: Single-speed sector period

- **WHEN** a read is active at single speed
- **THEN** consecutive data-ready causes are 451584 cycles apart

#### Scenario: Double-speed sector period

- **WHEN** `Setmode` selects double speed and a read is active
- **THEN** consecutive data-ready causes are 225792 cycles apart

#### Scenario: Skips sectors while a cause is pending

- **WHEN** software leaves a data-ready cause unacknowledged for three sector periods
- **THEN** the next delivered sector is three positions later than the pending one

#### Scenario: End of disc

- **WHEN** reading reaches the lead-out
- **THEN** the controller posts the end cause and stops advancing

### Requirement: Read commands require CDDA for audio sectors

`ReadN` and `ReadS` SHALL fail with error byte `40h` when the sector at the read
position belongs to an audio track and `Setmode` bit 0 (CDDA) is clear. With
CDDA enabled the read SHALL proceed. `Setmode` bit 7 (double speed) SHALL NOT
enable audio reads.

#### Scenario: Audio sector without CDDA

- **WHEN** a read is positioned on an audio track and `Setmode` bit 0 is clear
- **THEN** the controller posts the error cause with error byte `40h` and
  delivers no sectors

#### Scenario: Audio sector with CDDA

- **WHEN** a read is positioned on an audio track and `Setmode` bit 0 is set
- **THEN** the controller delivers the audio sectors through the data port

#### Scenario: Double speed does not enable audio

- **WHEN** `Setmode` sets only bit 7 and a read is positioned on an audio track
- **THEN** the controller posts the error cause with error byte `40h`

### Requirement: The data port exposes a 2048- or 2340-byte window

After a data-ready cause, setting `BFRD` SHALL prepare the current sector and
set the data-request flag while bytes remain. `RDDATA` SHALL return the sector
in 2048-byte or 2340-byte form according to `Setmode` bit 5, padding or
repeating bytes at the end as documented, and SHALL clear the data-request flag
when the window is exhausted.

#### Scenario: 2048-byte window

- **WHEN** `Setmode` bit 5 is clear and a Mode 2 Form 1 sector is read
- **THEN** the data port returns 2048 bytes of user data

#### Scenario: 2340-byte window

- **WHEN** `Setmode` bit 5 is set
- **THEN** the data port returns the sector from its header onward, omitting the 12 sync bytes

#### Scenario: Data request clears

- **WHEN** software reads the last byte of the prepared window
- **THEN** the data-request flag clears

### Requirement: Mode and filter commands control sector delivery

`Setmode` SHALL record speed, sector size, XA mode, filtering, report mode,
auto-pause, and CDDA selection. With XA mode enabled, Mode 2 real-time audio
sectors SHALL NOT produce a data-ready cause. With filtering enabled, real-time
audio sectors whose file or channel differs from `Setfilter` SHALL NOT produce
a data-ready cause. All other sectors SHALL be delivered.

#### Scenario: Real-time XA is consumed

- **WHEN** XA mode is enabled and the next sector is a real-time audio sector
- **THEN** no data-ready cause is posted for it

#### Scenario: Data sectors still arrive

- **WHEN** XA mode is enabled and the next sector is a data sector
- **THEN** a data-ready cause is posted

#### Scenario: Filter mismatch

- **WHEN** filtering is enabled, the sector is real-time audio, and its file or channel differs from the filter
- **THEN** no data-ready cause is posted

### Requirement: Init, Pause, and Stop control the drive state

`Init` SHALL abort reading, set the mode to `20h`, start the motor, and complete.
`Pause` SHALL stop reading while keeping the motor on, but SHALL fail while a
seek is pending. `Stop` SHALL stop reading and clear the motor bit. Each SHALL
report the status before and after the transition.

#### Scenario: Init selects whole-sector size

- **WHEN** `Init` completes
- **THEN** `Getparam` reports mode `20h`

#### Scenario: Pause clears reading

- **WHEN** `Pause` completes during an active read
- **THEN** the status byte no longer reports reading

#### Scenario: Stop clears the motor

- **WHEN** `Stop` completes
- **THEN** the status byte no longer reports the motor on

#### Scenario: Pause during an explicit seek

- **WHEN** `Pause` is sent while a `SeekL` or `SeekP` seek is still in progress
- **THEN** the controller posts the error cause with error byte `80h`, and the
  seek keeps running to its target

#### Scenario: Pause during an implicit read seek

- **WHEN** `Pause` is sent while the implicit seek at the start of `ReadN`,
  `ReadS`, or `Play` is still in progress
- **THEN** the controller posts the error cause with error byte `80h`, and the
  seek keeps running to its target

#### Scenario: Pause after the seek completes

- **WHEN** `Pause` is sent after the seek has finished
- **THEN** the controller acknowledges and completes, the status byte no longer
  reports reading, and the motor bit stays set

### Requirement: MotorOn reflects the motor state

Command `07h` SHALL start the drive motor and acknowledge and complete with the
resulting status. When the motor is already on it SHALL fail with error byte
`20h`. It SHALL NOT stop reading or playback. With no disc mounted the drive
stays inert, per *An empty drive keeps the device inert*.

#### Scenario: Motor already on

- **WHEN** software sends command `07h` while the motor is spinning
- **THEN** the controller posts the error cause with error byte `20h` and the
  drive state is unchanged

#### Scenario: MotorOn starts a stopped drive

- **WHEN** software sends command `07h` after `Stop`
- **THEN** the controller acknowledges and completes, and the status byte reports
  the motor on

#### Scenario: MotorOn does not pause reading

- **WHEN** software sends command `07h` during an active read
- **THEN** the read continues and the status byte still reports reading

### Requirement: A repeated Init is dropped while one is completing

While an `Init` completion response is still queued, a further `Init` SHALL be
discarded without posting an acknowledge or an error, so the pending acknowledge
and completion are unaffected.

#### Scenario: Second Init before the completion is read

- **WHEN** software sends `Init` twice before reading the first completion
- **THEN** the controller posts exactly one acknowledge and one completion, and
  the second command produces no response

#### Scenario: Init after the completion is read

- **WHEN** software sends `Init` again after the first completion has been read
- **THEN** the controller acknowledges and completes as for a fresh `Init`

### Requirement: GetID reports a licensed disc for the console region

`GetID` SHALL acknowledge and then complete with a status byte, flags, disc type
`20h`, an ATIP byte, and the four-byte SCEx string matching the console region:
`SCEA` for America, `SCEE` for Europe, and `SCEI` for Japan. The console region
SHALL win when it differs from the mounted disc's license area.

#### Scenario: Completion starts with the drive status

- **WHEN** `GetID` completes after spinning the drive up
- **THEN** the first completion byte is the drive status with the motor bit set

#### Scenario: American image

- **WHEN** `GetID` runs on a machine whose region is America
- **THEN** the completion response ends with `53h 43h 45h 41h` (`SCEA`)

#### Scenario: European image

- **WHEN** `GetID` runs on a machine whose region is Europe
- **THEN** the completion response ends with `53h 43h 45h 45h` (`SCEE`)

#### Scenario: Japanese image

- **WHEN** `GetID` runs on a machine whose region is Japan
- **THEN** the completion response ends with `53h 43h 45h 49h` (`SCEI`)

#### Scenario: Console and disc regions differ

- **WHEN** `GetID` runs on an American machine with a European disc mounted
- **THEN** the completion response reports `SCEA`

### Requirement: Test commands report controller identity

Test subfunction `20h` SHALL return the controller date and version bytes,
`21h` SHALL return the door and head switches, and `22h` SHALL return the
console region string: `for U/C` for America, `for Europe` for Europe, and
`for Japan` for Japan. An unknown subfunction SHALL return the
invalid-subfunction error.

#### Scenario: Version

- **WHEN** software sends `Test 20h`
- **THEN** the acknowledge contains four bytes: year, month, day, and version

#### Scenario: Region string

- **WHEN** software sends `Test 22h` on a machine whose region is America
- **THEN** the acknowledge contains `for U/C`

#### Scenario: European region string

- **WHEN** software sends `Test 22h` on a machine whose region is Europe
- **THEN** the acknowledge contains `for Europe`

#### Scenario: Japanese region string

- **WHEN** software sends `Test 22h` on a machine whose region is Japan
- **THEN** the acknowledge contains `for Japan`

#### Scenario: Unknown subfunction

- **WHEN** software sends a Test subfunction the controller does not implement
- **THEN** the controller posts the error cause with error byte `10h`

### Requirement: A decoder reset clears decoder state

Setting `HCLRCTL` bit 7 or resetting the machine SHALL return the decoder to
bank 0 with empty FIFOs, no visible cause, and reset audio and data buffers. The
disc image SHALL remain mounted, and a decoder reset SHALL NOT spin down the
motor, move the head, or stop an active read or playback.

#### Scenario: Reset clears a pending cause

- **WHEN** a cause is visible and software sets `HCLRCTL` bit 7
- **THEN** `HINTSTS` reads zero and `HINTMSK` is cleared

#### Scenario: Reset keeps the motor and position

- **WHEN** software sets `HCLRCTL` bit 7 while the drive is reading
- **THEN** the motor stays on, the head position is unchanged, and reading continues

#### Scenario: Reset keeps the disc

- **WHEN** the machine is reset with an image mounted
- **THEN** a following `GetTN` still reports the disc's track range

### Requirement: An empty drive keeps the device inert

With no disc image attached, the controller SHALL NOT raise interrupts and its
registers SHALL read as zero, so BIOS, CPU, and GPU runs behave as they did
before the device existed.

#### Scenario: No image reads zero

- **WHEN** software reads `0x1F801800` with no image attached
- **THEN** all eight bits are zero and interrupt source 2 is not asserted

#### Scenario: BIOS boot is unchanged

- **WHEN** the emulator boots the BIOS with no `--cd` argument
- **THEN** the boot reaches the sideload hook within the existing budget

### Requirement: Play starts an audio track

`Play` SHALL start CD-DA playback at the pending `Setloc` target, or at the
current position when no `Setloc` is pending. A track parameter SHALL start that
track, and a parameter above the last track SHALL restart the current track. The
command SHALL acknowledge with the seeking bit, complete an emulated seek, and
then report playing. A data track SHALL be rejected with an error and SHALL NOT
start playback.

#### Scenario: Play an audio track
- **WHEN** software sends `Play` with the number of an audio track
- **THEN** the drive acknowledges, reports the playing status bit, and supplies that track's frames

#### Scenario: Play uses the pending Setloc
- **WHEN** software sends `Setloc` for a position inside an audio track and then sends `Play` with no parameter
- **THEN** playback starts at the `Setloc` position rather than the track's start

#### Scenario: Play resumes at the current position
- **WHEN** software sends `Play` with no parameter and no `Setloc` is pending
- **THEN** playback starts at the current position

#### Scenario: Play reports seeking
- **WHEN** `Play` needs to move the head
- **THEN** the acknowledge reports seeking and the playing bit appears only after the seek completes

#### Scenario: Play rejects a data track
- **WHEN** `Play` names a data track
- **THEN** the drive reports an error and does not enter the playing state

#### Scenario: Play stops data reading
- **WHEN** `Play` is issued while the drive is reading data sectors
- **THEN** data delivery stops and CD-DA playback starts

### Requirement: CD-DA playback advances one frame per output frame

While playing, the drive SHALL expose exactly one stereo frame for each SPU
output frame. A 2352-byte audio sector SHALL supply 588 frames in order, and
the cursor SHALL move to the next sector when the current sector is exhausted.
Each frame SHALL be signed 16-bit little-endian left then right.

#### Scenario: One sector is 588 frames
- **WHEN** playback starts at a sector boundary
- **THEN** the first 588 requested frames come from that sector

#### Scenario: Frames keep their order
- **WHEN** known samples are stored at the start of an audio sector
- **THEN** the supplied frames match them in order

#### Scenario: The next sector follows
- **WHEN** the 588th frame of a sector has been supplied
- **THEN** the next frame comes from the following sector

### Requirement: Audio playback stops at the end of the track

At the end of the audio track or at the lead-out, playback SHALL stop, the
playing status bit SHALL clear, and the drive SHALL supply silence. When the
mode auto-pause bit is set, the drive SHALL also report the end cause.

#### Scenario: Track end stops playback
- **WHEN** the last frame of the last sector of the track has been supplied
- **THEN** the playing status clears and further frames are silent

#### Scenario: Auto-pause reports the end
- **WHEN** the mode auto-pause bit is set and the track ends
- **THEN** the drive reports the end cause

### Requirement: The CD volume matrix scales playback

Playback SHALL apply the ATV0 through ATV3 matrix to every frame, where ATV0
scales left-to-left, ATV1 left-to-right, ATV2 right-to-right, and ATV3
right-to-left. Until software writes the matrix, it SHALL be unity, so left
stays left and right stays right at full volume.

#### Scenario: Unity matrix
- **WHEN** the matrix has never been written
- **THEN** each frame's left and right samples pass through unchanged

#### Scenario: Swap channels
- **WHEN** the matrix routes left input to the right output and right input to the left output
- **THEN** the supplied frames have their channels swapped

#### Scenario: Scale one side
- **WHEN** ATV0 is set to half volume and the other terms remain unity
- **THEN** the left output is half the left input and the right output is unchanged

### Requirement: Mute and Demute control CD audio

`Mute` SHALL silence CD-DA output without stopping playback, and `Demute`
SHALL restore it. Both commands SHALL acknowledge.

#### Scenario: Mute silences without stopping
- **WHEN** `Mute` is sent during playback
- **THEN** supplied frames are silent while the playing status remains set

#### Scenario: Demute restores the sound
- **WHEN** `Demute` is sent after `Mute`
- **THEN** the track's frames are supplied again

### Requirement: Command pickup and the first response take time

The controller SHALL keep `BUSYSTS` set for a command-pickup delay before
posting the first response. The delay SHALL be about 1.5 ms for normal commands
and about 2.4 ms for `Init`, matching the documented HC05 pickup and
initialization times. The pickup SHALL take longer when a disc is mounted than
with an empty drive. A command that replaces one still pending SHALL inherit the
elapsed part of the delay instead of restarting it.

#### Scenario: Normal command pickup

- **WHEN** software writes a normal command
- **THEN** `BUSYSTS` stays set for about 1.5 ms before the acknowledge cause appears

#### Scenario: Init pickup

- **WHEN** software writes `Init`
- **THEN** `BUSYSTS` stays set for about 2.4 ms before the acknowledge cause appears

#### Scenario: Disc present takes longer

- **WHEN** the same command is written once with a disc mounted and once with
  an empty drive
- **THEN** the disc-present pickup delay is longer

#### Scenario: Replacement inherits the delay

- **WHEN** a command replaces one that has already spent part of its pickup
  delay
- **THEN** the replacement is not held for a full fresh delay

### Requirement: Drive causes wait for a pending command response

A drive-generated cause (data ready, end, or error) SHALL NOT become visible
while a command response is pending or visible. The controller SHALL hold it
until the command response has been cleared, then post it after at least the
minimum spacing between consecutive interrupts.

#### Scenario: Sector decoded during a command

- **WHEN** a sector becomes ready while an acknowledge cause is still visible
- **THEN** `HINTSTS` keeps showing the acknowledge until software clears it

#### Scenario: Drive cause follows the command

- **WHEN** software clears the command cause
- **THEN** the held drive cause becomes visible only after the minimum
  inter-interrupt spacing

#### Scenario: Command result is not replaced

- **WHEN** software reads the result FIFO for a command while a sector is
  waiting
- **THEN** the bytes belong to the command response, not to the sector

### Requirement: A second command is handled deterministically

Writing a command while another command is latched but not yet executed SHALL
follow one rule. A new command that requires at least as many parameters as the
latched one SHALL replace it and inherit its remaining pickup delay. Otherwise
the controller SHALL clear the parameter FIFO and keep the latched command,
which then completes with the incorrect-parameter error. Replacing a command
SHALL NOT clear a cause that is already queued.

#### Scenario: A command with more parameters replaces the pending one

- **WHEN** `ReadN` is pending and software writes `Setloc` with its parameters
- **THEN** `Setloc` is acknowledged and `ReadN` posts no response

#### Scenario: A command with fewer parameters is refused

- **WHEN** `Setloc` is pending and software writes `ReadN` before `Setloc`
  executes
- **THEN** `Setloc` keeps the slot, its cleared parameter FIFO produces the
  incorrect-parameter error, and `ReadN` posts no response

#### Scenario: Replacement keeps queued causes

- **WHEN** a command is replaced while a completion cause is still queued
- **THEN** that cause is still delivered after the replacement's own response

### Requirement: ReadTOC acknowledges and completes

On a vC1 or later controller, command `1Eh` (`ReadTOC`) SHALL stop any active
read or playback and acknowledge with the status byte, then complete with the
resulting status. The command SHALL NOT deliver TOC bytes; the table is read
with `GetTN` and `GetTD`.

#### Scenario: ReadTOC completes

- **WHEN** software sends command `1Eh`
- **THEN** the controller posts an acknowledge and then a completion, both carrying the status byte

#### Scenario: ReadTOC stops active reading

- **WHEN** `ReadTOC` is sent while a data read is active
- **THEN** the read stops, the reading status bit clears, the motor stays on, and the command completes

#### Scenario: ReadTOC does not deliver TOC data

- **WHEN** the completion response has been read
- **THEN** no data-ready cause or TOC byte stream follows from `ReadTOC` itself

### Requirement: Real-time XA-ADPCM is decoded into the CD audio path

With `Setmode` bit 6 (XA-ADPCM) enabled, a Mode 2 real-time audio sector SHALL
be decoded and supplied to the SPU CD input instead of the data port. Matching
sectors SHALL be queued at delivery and decoded as the current sector's frames
are exhausted. When `Setmode` bit 3 (filter) is enabled, a sector whose file or
channel differs from `Setfilter` SHALL be skipped. `HSTS` bit 2 SHALL report
while XA playback is active or queued sectors remain.

#### Scenario: Matching XA sector is decoded

- **WHEN** XA mode is enabled and a real-time audio sector matches the filter
- **THEN** its audio is supplied to the SPU CD input and no data-ready cause is posted

#### Scenario: Filter mismatch is skipped

- **WHEN** filtering is enabled and a real-time audio sector's file or channel differs from `Setfilter`
- **THEN** the sector produces no audio and no data-ready cause

#### Scenario: XA disabled delivers data

- **WHEN** `Setmode` bit 6 is clear and the sector is a real-time audio sector
- **THEN** the sector is delivered through the data port as before

#### Scenario: Playback status

- **WHEN** XA audio is playing or sectors are queued
- **THEN** `HSTS` bit 2 reads one and returns to zero when playback ends and the queue is drained

#### Scenario: Burst consumption crosses a sector boundary

- **WHEN** two matching XA sectors are delivered before any frames are consumed, and frames for both sectors are then requested in one burst
- **THEN** after the stream-start priming interval, the supplied frames are the first sector's frames followed by the second sector's, with no silence or skipped samples between them

### Requirement: Queued XA sectors play contiguously in delivery order

XA sectors SHALL be supplied to the SPU CD input contiguously and in delivery
order, independently of how consumption is paced relative to guest cycles.
Consumption pacing SHALL NOT affect which samples are supplied or their order.

#### Scenario: Interleaved delivery and consumption

- **WHEN** XA sectors are consumed at the guest-cycle pace (one sector delivered per sector consumed)
- **THEN** the supplied sector frames are identical and in the same order as consuming the same sectors in bursts after delivery

#### Scenario: Consumption ahead of delivery

- **WHEN** the current sector is exhausted and no further sector has been delivered
- **THEN** the CD input supplies silence until the next matching sector is delivered, and that sector then plays from its first frame

#### Scenario: Stream start primes one sector of lag

- **WHEN** the first XA sector is delivered to an idle CD input (no sector playing or queued)
- **THEN** the CD input supplies silence for one priming interval (2352 output frames) before the first sector's frames, and later sectors follow contiguously

### Requirement: XA queue overflow drops the oldest queued sector

The XA queue SHALL have a bounded depth. When a matching sector is delivered to
a full queue, the oldest queued sector SHALL be dropped; the sector currently
playing SHALL NOT be overwritten, and no silence SHALL be inserted at the drop
point.

#### Scenario: Producer runs ahead of consumption

- **WHEN** more matching sectors are delivered than the queue depth while frames are rarely consumed, and consumption then resumes
- **THEN** playback continues from the current sector into the newest queued sectors, skipping only the dropped oldest queued sector

### Requirement: Stream transitions clear queued XA audio

Pausing, seeking, restarting a read, stopping playback, and resetting the
decoder SHALL discard the currently playing XA sector's remainder and all
queued XA sectors, so no audio from before the transition is supplied
afterwards.

#### Scenario: Seek discards queued sectors

- **WHEN** XA sectors are queued and software seeks to a new position and starts a new read
- **THEN** the first supplied XA frames come from a sector delivered after the seek, not from the pre-seek queue

#### Scenario: Pause discards queued sectors

- **WHEN** XA sectors are queued and software sends `Pause`
- **THEN** no further frames from the queued sectors are supplied after the pause completes

### Requirement: GetQ reports subchannel Q

Command `1Dh` SHALL acknowledge and complete with the ten-byte subchannel Q
payload and the peak level byte. An unsupported request SHALL return the
invalid-parameter error.

#### Scenario: GetQ returns Q data

- **WHEN** software sends command `1Dh`
- **THEN** the completion contains ADR/control, track, index, relative and absolute MSF, and CRC bytes

#### Scenario: Peak byte follows Q

- **WHEN** the ten Q bytes have been read from the completion
- **THEN** one more byte reports the peak level

#### Scenario: Unsupported request

- **WHEN** software sends a `1Dh` parameter the controller does not support
- **THEN** the controller posts the error cause with error byte `10h`

### Requirement: CD-ROM timing events are serviced at their scheduled cycle

Under the scheduled run, the CD-ROM next deadline SHALL be the earliest
nonzero command-pickup, response-promotion, interrupt-spacing, seek, or sector
timer, or a state transition that makes queued work runnable. The scheduler
SHALL stop at that cycle (within block granularity), and each timer SHALL be
advanced by the exact elapsed cycles when serviced or when software accesses
the controller.

#### Scenario: Command pickup expires on schedule

- **WHEN** a command's pickup timer expires inside a scheduled run
- **THEN** the response cause becomes visible at the expiry cycle, not at a later fixed batch boundary

#### Scenario: Sector delivery follows the sector period

- **WHEN** a read is active under the scheduled run
- **THEN** consecutive data-ready causes remain exactly one sector period apart at single or double speed

#### Scenario: Seek completes on its timer

- **WHEN** a seek timer expires inside a scheduled run
- **THEN** the seek completes at that cycle and status stops reporting seeking

#### Scenario: Register read reflects elapsed timers

- **WHEN** software reads a CD-ROM register after idle cycles with no scheduler service
- **THEN** timers that expired in between are applied before the value is returned

#### Scenario: Clearing a cause promotes queued work

- **WHEN** software clears the visible cause while a response or command is waiting
- **THEN** the cleared state is serviced immediately, and any queued cause still waits for its interrupt spacing or promotion timer

#### Scenario: No wake while the drive is idle

- **WHEN** all CD-ROM timers have expired, no seek or sector delivery is active, and no queued work can become visible
- **THEN** the CD-ROM contributes no scheduled-run deadline

