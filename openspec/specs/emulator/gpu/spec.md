# emulator/gpu Specification

## Purpose

Defines how the emulated PlayStation GPU decodes drawing commands, maintains draw
state, transfers data into VRAM, and rasterizes polygons and rectangles into its
1024x512 15-bit frame buffer.

## Requirements

### Requirement: GP0 drawing commands decode by opcode

The GPU SHALL accept the GP0 polygon (`0x20`-`0x3F`) and rectangle (`0x60`-`0x7F`)
command families, derive each command's parameter count from the full opcode byte,
and consume exactly that many words before accepting the next command.

#### Scenario: Flat triangle
- **WHEN** a flat untextured triangle command is followed by three vertex words
- **THEN** the triangle is drawn after the third vertex word and the next word is treated as a new command

#### Scenario: Gouraud textured quad
- **WHEN** a Gouraud textured quad command is followed by three additional color words, four vertex words, and four texture words
- **THEN** the quad is drawn after the final texture word

#### Scenario: Incomplete command
- **WHEN** a command word is followed by fewer parameter words than the opcode requires
- **THEN** no primitive is drawn and the received words remain buffered as that command's parameters

### Requirement: Draw state applies to subsequent primitives

The GPU SHALL latch draw mode, texture window, drawing area, drawing offset, and
mask-bit settings from their GP0 commands and SHALL apply the current values to
every primitive drawn afterwards.

#### Scenario: Drawing area clips output
- **WHEN** the drawing area is set and a primitive extends beyond it
- **THEN** only pixels inside the drawing area are written

#### Scenario: Drawing offset shifts geometry
- **WHEN** a non-zero drawing offset is set
- **THEN** subsequent primitives are shifted by that offset before clipping

#### Scenario: Draw mode changes take effect
- **WHEN** a draw-mode command changes the semi-transparency mode or texture depth
- **THEN** later primitives use the new setting while earlier pixels remain unchanged

### Requirement: Drawing area bounds are inclusive

The GPU SHALL treat the drawing area's right and bottom coordinates as inclusive
and SHALL clamp the resulting bounds to the VRAM dimensions.

#### Scenario: Pixel on the right edge
- **WHEN** a primitive covers X equal to the drawing area's right coordinate
- **THEN** that pixel is written

#### Scenario: Pixel on the bottom edge
- **WHEN** a primitive covers Y equal to the drawing area's bottom coordinate
- **THEN** that pixel is written

#### Scenario: Inverted drawing area
- **WHEN** the left coordinate exceeds the right coordinate or the top exceeds the bottom
- **THEN** no pixels are written

### Requirement: GP1 reset restores draw state

The GPU SHALL restore draw mode, texture window, drawing area, drawing offset, mask
settings, and the pending command buffer to their power-on values when it receives a
GP1 soft reset command.

#### Scenario: Reset clears latched state
- **WHEN** draw state has been changed and a GP1 reset command is received
- **THEN** primitives drawn after the reset use the power-on drawing values

#### Scenario: Reset abandons an incomplete command
- **WHEN** a multi-word command is partially received and a GP1 reset command is received
- **THEN** the partial command is discarded and the next GP0 word starts a new command

### Requirement: GPU info commands expose draw state

The GPU SHALL latch the requested value when `GP1(0x10)` is written and SHALL
return it on the next GPUREAD when no VRAM readback is active.

#### Scenario: Read draw area top-left
- **WHEN** `GP1(0x10)` subcommand `0x03` is written after the draw area top-left was set
- **THEN** GPUREAD returns the current left and top coordinates

#### Scenario: Read draw area bottom-right
- **WHEN** `GP1(0x10)` subcommand `0x04` is written
- **THEN** GPUREAD returns the current right and bottom coordinates

#### Scenario: Read drawing offset
- **WHEN** `GP1(0x10)` subcommand `0x05` is written
- **THEN** GPUREAD returns the current X and Y drawing offsets

#### Scenario: Read texture window
- **WHEN** `GP1(0x10)` subcommand `0x02` is written
- **THEN** GPUREAD returns the current texture-window register

#### Scenario: Read GPU version
- **WHEN** `GP1(0x10)` subcommand `0x07` is written
- **THEN** GPUREAD returns the emulated GPU version

#### Scenario: Unsupported info subcommand
- **WHEN** `GP1(0x10)` is written with a subcommand that returns nothing
- **THEN** GPUREAD retains its previous latched value

### Requirement: GP1(0x09) leaves the 1MB VRAM model unchanged

The GPU SHALL accept `GP1(0x09)` and latch its upper-VRAM enable bit without
changing the emulated 1MB VRAM size or addressing.

#### Scenario: Upper-VRAM enable is accepted
- **WHEN** `GP1(0x09)` is written with bit 0 set
- **THEN** the command is accepted and VRAM accesses still wrap within 1MB

### Requirement: Polygons render as filled spans

The GPU SHALL rasterize triangles and quads as filled areas, splitting each quad
into the triangles formed by vertices 1-2-3 and 2-3-4, and SHALL interpolate vertex
colors and texture coordinates linearly in screen space.

#### Scenario: Triangle fill rule
- **WHEN** a polygon covers a pixel center
- **THEN** that pixel is written, and a pixel beyond the polygon's span for that scanline is skipped, except that an edge landing exactly on an integer column still writes that column

#### Scenario: Quad diagonal
- **WHEN** a quad is drawn
- **THEN** the shared diagonal is filled exactly once and no gap appears between the two triangles

#### Scenario: Affine interpolation
- **WHEN** a Gouraud-shaded or textured polygon spans the screen
- **THEN** its colors and texture coordinates change linearly across each scanline

#### Scenario: Edge length rejection
- **WHEN** a polygon edge exceeds the documented 1023-pixel horizontal or 511-pixel vertical limit
- **THEN** the polygon is not drawn

### Requirement: Rectangles render as axis-aligned spans

The GPU SHALL draw rectangles as axis-aligned spans and SHALL support variable,
1x1, 8x8, and 16x16 sizes with width and height masked to their documented field
widths.

#### Scenario: Masked zero size draws nothing
- **WHEN** a variable rectangle's raw width or height masks to zero
- **THEN** no pixels are written

#### Scenario: Fixed sprite sizes
- **WHEN** an 8x8 or 16x16 rectangle command is received
- **THEN** a rectangle of that exact size is drawn at the vertex position

### Requirement: Polylines render segments

The GPU SHALL draw each pair of polyline vertices as a line segment, supporting
flat and Gouraud shading, applying the drawing offset and inclusive drawing-area
clip, and terminating on the documented `0x50005000` word.

#### Scenario: Flat polyline
- **WHEN** a flat polyline command is followed by two or more vertex words and a terminator
- **THEN** a line is drawn between each consecutive pair of vertices

#### Scenario: Gouraud polyline
- **WHEN** a Gouraud polyline command is followed by alternating color and vertex words
- **THEN** each segment interpolates its endpoint colors

#### Scenario: Polyline terminator
- **WHEN** the `0x50005000` word is received at a vertex boundary
- **THEN** the polyline ends and the next word is treated as a new command

#### Scenario: Polyline clipping
- **WHEN** a segment extends outside the drawing area
- **THEN** only the pixels inside the area are written

### Requirement: Textured primitives sample VRAM

The GPU SHALL sample 4-bit, 8-bit, and 15-bit texture pages from VRAM, resolve
4-bit and 8-bit texels through the CLUT carried by the primitive, apply the texture
window, and skip texels whose color value is zero.

#### Scenario: CLUT lookup
- **WHEN** a 4-bit or 8-bit textured primitive is drawn
- **THEN** each texel index selects a 15-bit color from the primitive's CLUT position

#### Scenario: Zero texel is transparent
- **WHEN** a sampled texel is zero
- **THEN** the destination pixel is left unchanged

#### Scenario: Texture window wraps coordinates
- **WHEN** interpolated texture coordinates fall outside the texture window
- **THEN** they are wrapped within the window before sampling

### Requirement: Textured color and dithering follow GPU rules

The GPU SHALL apply modulation as `(texel * vertex_color) / 128` with per-channel
saturation and SHALL apply the documented 4x4 dither matrix only to Gouraud-shaded
or modulated polygons.

#### Scenario: Neutral modulation
- **WHEN** a modulated primitive uses vertex color `0x808080`
- **THEN** the sampled texel color is unchanged except for 5-bit quantization

#### Scenario: Modulation saturation
- **WHEN** modulation produces a channel value above 255
- **THEN** the channel is clamped to its maximum instead of wrapping

#### Scenario: Rectangles do not dither
- **WHEN** dithering is enabled and a rectangle is drawn
- **THEN** its pixels are quantized without a dither offset

### Requirement: Semi-transparency blends with the destination

The GPU SHALL implement the four semi-transparency modes against the destination
pixel in VRAM with saturating channel arithmetic, and SHALL apply blending to a
textured pixel only when that texel's semi-transparency flag is set. Polygon,
rectangle, line, and polyline commands SHALL blend when their primitive's
semi-transparency bit is set.

#### Scenario: All four modes
- **WHEN** a semi-transparent primitive is drawn over an existing pixel
- **THEN** the result matches the selected mode: `B/2+F/2`, `B+F`, `B-F`, or `B+F/4`

#### Scenario: Non-semi texel writes as-is
- **WHEN** semi-transparency is enabled but the sampled texel's flag is clear
- **THEN** the texel color is written without blending

#### Scenario: Saturation
- **WHEN** a blend produces a channel above its maximum or below zero
- **THEN** the channel is clamped instead of wrapping

#### Scenario: Semi-transparent line
- **WHEN** a line command with its semi-transparency bit set crosses an existing pixel
- **THEN** the pixel is blended with the selected mode instead of overwritten

### Requirement: Mask bit protects and marks pixels

The GPU SHALL set bit 15 on written pixels when set-mask-while-drawing is enabled,
and SHALL skip a write when check-mask-before-drawing is enabled and the destination
pixel already has bit 15 set.

#### Scenario: Check mask skips writes
- **WHEN** check-mask is enabled and a primitive covers a pixel whose bit 15 is set
- **THEN** that pixel is not modified

#### Scenario: Set mask marks writes
- **WHEN** set-mask is enabled
- **THEN** pixels written by primitives and copy transfers have bit 15 set

#### Scenario: Fill ignores the mask
- **WHEN** a fill command runs with mask settings enabled
- **THEN** the fill writes normally and neither checks nor sets bit 15

### Requirement: VRAM transfer commands move pixels

The GPU SHALL implement fill (`0x02`), VRAM-to-VRAM copy (`0x80`), and CPU-to-VRAM
upload (`0xA0`), including documented size masking and per-axis wrapping at the VRAM
edges.

#### Scenario: Fill aligns and masks its rectangle
- **WHEN** a fill command carries unaligned or oversized coordinates
- **THEN** the position and size are masked and aligned as documented, and a masked size of zero draws nothing

#### Scenario: CPU upload writes halfword pairs
- **WHEN** a CPU-to-VRAM upload provides a word per pixel pair
- **THEN** both halfwords are written to successive VRAM positions in the destination rectangle

#### Scenario: Transfer wraps at the edge
- **WHEN** a transfer extends past the right or bottom VRAM edge
- **THEN** it wraps within that axis without carrying into the other axis

#### Scenario: Copy size zero means maximum
- **WHEN** a copy command's raw width or height is zero
- **THEN** the maximum size for that axis is used

### Requirement: GPU status reads report ready state

The GPU SHALL return the documented reset value from its status register. GPUSTAT
bit 26 (IDLE) SHALL report whether the GPU can accept the next command word, bit
28 (WFEP) SHALL report whether the GP0 write FIFO is empty, and bit 25 (DREQ)
SHALL follow the GP1(04) DMA direction. The ready bits SHALL be asserted after
reset and SHALL return to ready after the GPU consumes the last queued command
word.

#### Scenario: GPUSTAT after reset
- **WHEN** the status register is read after reset
- **THEN** the documented reset value is returned with the command-receive and DMA-ready bits asserted

#### Scenario: Queued command completion
- **WHEN** command words are queued and the GPU consumes the last one
- **THEN** IDLE and WFEP report ready again

#### Scenario: DREQ follows DMA direction
- **WHEN** `GP1(04)` selects a DMA direction
- **THEN** GPUSTAT bit 25 reports that direction's documented request state

#### Scenario: Upload waiting for image data
- **WHEN** a `0xA0` upload has consumed its parameters and is waiting for pixel words
- **THEN** IDLE reads zero, WFEP reads one, and DREQ reads one for directions 1 and 2

### Requirement: GP1(01) ends a pending CPU-to-VRAM upload

Writing `GP1(01)` SHALL abandon a pending `GP0(0xA0)` upload, discard any
buffered image words, and make the next GP0 word start a new command.

#### Scenario: Upload aborted

- **WHEN** an `0xA0` upload is awaiting more pixel words and software writes `GP1(01)`
- **THEN** the upload ends and the next GP0 word is decoded as a command

#### Scenario: Drawing resumes

- **WHEN** an upload is aborted and software then sends a polygon command
- **THEN** the polygon is drawn normally

### Requirement: Unimplemented GP1 commands are ignored

Only GP1 commands `00h` through `09h`, `10h` through `1Fh`, and the `50h`,
`90h`, and `D0h` aliases of `GP1(10h)` SHALL act. Every other GP1 command byte
SHALL be ignored without changing draw state, display state, or DMA direction.

#### Scenario: No reset from 40h

- **WHEN** software writes `GP1(40h)`
- **THEN** draw state, display state, and DMA direction are unchanged

#### Scenario: No reset from C0h

- **WHEN** software writes `GP1(C0h)`
- **THEN** the GPU does not perform a soft reset

#### Scenario: Info alias still works

- **WHEN** software writes `GP1(50h)` with an info subcommand
- **THEN** GPUREAD returns the requested value as for `GP1(10h)`

### Requirement: GP0 interrupt request raises IRQ1

The GPU SHALL set GPUSTAT bit 24 and request interrupt source 1 when it receives
GP0 `0x1F`, and `GP1(0x02)` SHALL clear bit 24 and the request.

#### Scenario: Interrupt request
- **WHEN** GP0 `0x1F` is received
- **THEN** GPUSTAT bit 24 reads one and interrupt source 1 is requested

#### Scenario: Interrupt acknowledge
- **WHEN** `GP1(0x02)` is received while the request is active
- **THEN** GPUSTAT bit 24 clears and source 1 is no longer requested

### Requirement: GPUSTAT mirrors display control

The GPU SHALL reflect `GP1(0x03)` in GPUSTAT bit 23 and `GP1(0x08)` in GPUSTAT
bits 17-22, preserving all other status bits.

#### Scenario: Display disable bit
- **WHEN** `GP1(0x03)` disables the display
- **THEN** GPUSTAT bit 23 reads one

#### Scenario: Display mode bits
- **WHEN** `GP1(0x08)` selects a resolution, video mode, color depth, or interlace setting
- **THEN** the corresponding GPUSTAT bits report the selected mode

#### Scenario: Other status bits survive
- **WHEN** the display control registers change
- **THEN** the DMA, ready, interrupt, and field bits keep their values

### Requirement: GPU scanline clock follows NTSC line timing

The GPU SHALL advance one scanline per 2152.5 CPU cycles of emulated time while
the machine is running.

#### Scenario: Scanline advances after one line period
- **WHEN** 2152.5 CPU cycles of emulated time elapse
- **THEN** the GPU scanline counter advances by one

#### Scenario: A full non-interlaced field wraps
- **WHEN** a 240p field reaches 263 scanlines
- **THEN** the scanline counter wraps to line zero and the field completes

### Requirement: NTSC field length follows the interlace mode

The GPU SHALL use 263 lines for a non-interlaced NTSC field and SHALL alternate
263- and 262-line fields when 480i interlace is enabled.

#### Scenario: Non-interlaced field length
- **WHEN** interlace is disabled
- **THEN** every field is 263 lines

#### Scenario: Interlaced field alternation
- **WHEN** interlace is enabled
- **THEN** the long and short fields alternate between 263 and 262 lines

### Requirement: VBlank spans Y2 to Y1

The GPU SHALL consider the field to be in VBlank from the scanline equal to
`Y2` through the scanline before `Y1`, wrapping across the field boundary.

#### Scenario: Default NTSC VBlank window
- **WHEN** `Y1` is `0x10` and `Y2` is `0x100` in a 263-line field
- **THEN** lines `0x100` through `0x102` and `0x00` through `0x0F` are VBlank

#### Scenario: Mid-field range change
- **WHEN** `Y2` is changed to a later scanline in the same field
- **THEN** the new VBlank start is used when the scanline reaches it

### Requirement: VBlank requests IRQ0 once per field

The GPU SHALL signal one VBlank request when the scanline reaches `Y2`. The
machine SHALL deliver that request as interrupt source 0. The request SHALL
occur once per field and SHALL NOT repeat for the rest of the same VBlank.

#### Scenario: IRQ0 at the vertical display end
- **WHEN** the scanline reaches `Y2`
- **THEN** interrupt source 0 is requested and `I_STAT` bit 0 is set

#### Scenario: VBlank with the display disabled
- **WHEN** the display is disabled and the scanline reaches `Y2`
- **THEN** interrupt source 0 is still requested

### Requirement: Out-of-range Y2 still requests the field-boundary IRQ0

The GPU SHALL request IRQ0 once per field when `Y2` is outside the current field
length, treating the field end as the VBlank start. The request SHALL occur once
per field and SHALL NOT repeat within the same field. The hardware documentation
reports no IRQ in this case; the emulator keeps the field-boundary request so
software that waits on VBlank does not hang on an out-of-range `Y2`.

#### Scenario: Y2 past the last scanline

- **WHEN** `Y2` is greater than or equal to the current field length and the scanline reaches the field end
- **THEN** one VBlank request is generated for that field

#### Scenario: No repeat within the field

- **WHEN** `Y2` is out of range and the scanline remains in the wrapped VBlank window
- **THEN** no further VBlank request is generated for that field

### Requirement: Field wrap marks a frame boundary

The GPU SHALL mark one frame boundary each time the scanline wraps from the
last line of a field to line 0. Marking SHALL depend only on the field clock,
not on VBlank or IRQ0.

#### Scenario: Normal NTSC field
- **WHEN** the field is 263 lines and the scanline wraps from line 262 to line 0
- **THEN** exactly one frame boundary is marked

#### Scenario: Y2 past the field length
- **WHEN** `Y2` is greater than or equal to the field length
- **THEN** a frame boundary is still marked at each field wrap

#### Scenario: Equal Y1 and Y2
- **WHEN** `Y1` equals `Y2`
- **THEN** a frame boundary is still marked at each field wrap

### Requirement: Frontend presents on frame boundaries

The frontend SHALL present one frame per frame boundary and SHALL NOT wait for
a VBlank request to present. An out-of-range `Y2` SHALL NOT stop the frontend
from presenting the current VRAM contents.

#### Scenario: Out-of-range Y2 still presents
- **WHEN** `Y2` is outside the field length and the scanline wraps
- **THEN** the frontend presents the current display frame

#### Scenario: VBlank suppression is independent
- **WHEN** `Y2` is outside the field length
- **THEN** IRQ0 is still requested while frames continue to present

### Requirement: GPUSTAT bit 31 follows the scanline field state

The GPU SHALL report GPUSTAT bit 31 from the active scanline: alternating per
scanline across the visible picture in 240p, independent of the `Y1`..`Y2`
display window, and set only during the long field's displayed lines in 480i.
It SHALL read zero after the visible picture lines.

#### Scenario: 240p field bit
- **WHEN** consecutive scanlines are scanned in 240p
- **THEN** GPUSTAT bit 31 alternates between zero and one

#### Scenario: 240p VBlank bit
- **WHEN** the scanline is past the visible picture lines in 240p
- **THEN** GPUSTAT bit 31 reads zero

#### Scenario: Out-of-field display area
- **WHEN** `Y2` is outside the field length or the software display window
- **THEN** GPUSTAT bit 31 still alternates with the scanline across the visible picture

#### Scenario: 480i long and short fields
- **WHEN** the long field is in its displayed lines and the short field is active
- **THEN** bit 31 reads one in the long field's display and zero in the short field

### Requirement: GPUSTAT bit 13 reports the v2 field value

The GPU SHALL report GPUSTAT bit 13 as the held field flag while interlace is
off: one after reset and after the last interlaced frame was long, zero after
it was short. In 480i the bit SHALL report the active field, one for the long
field and zero for the short field, changing at the field boundary. The
hardware's additional intra-field transition relative to `Y2` is not
represented.

#### Scenario: Held value after interlace is turned off
- **WHEN** 480i is turned off during a short field
- **THEN** GPUSTAT bit 13 reads zero in the following 240p frames

#### Scenario: 240p reset value
- **WHEN** the GPU is reset into 240p
- **THEN** GPUSTAT bit 13 reads one

#### Scenario: 480i field values
- **WHEN** 480i interlace is active
- **THEN** bit 13 reads one during the long field and zero during the short field

### Requirement: Field updates preserve other GPUSTAT bits

Updating the field/scanline bits SHALL NOT change the draw-state, DMA,
display-enable, or GPU IRQ bits of GPUSTAT.

#### Scenario: Draw and DMA bits survive a field update
- **WHEN** the scanline crosses VBlank and GPUSTAT bit 31/13 change
- **THEN** the other GPUSTAT bits retain their previous values

### Requirement: GP1 reset restores display timing defaults

A GP1 soft reset SHALL restore `Y1=0x10`, `Y2=0x100`, 256x240 NTSC mode, and
display off, and SHALL restart the field clock at the beginning of a field.

#### Scenario: Reset restarts VBlank timing
- **WHEN** GP1(00) is written after changing the display range
- **THEN** subsequent VBlank requests use the default range and the restarted field clock

### Requirement: Timing register writes apply at the next boundary

Writes to `GP1(07)` and `GP1(08)` SHALL take effect at the next scanline or
field boundary. Exact historical mid-frame transition behavior is not required
by this change.

#### Scenario: New vertical range takes effect
- **WHEN** `Y2` is written while a field is running
- **THEN** the new VBlank start applies no later than the next scanline

#### Scenario: New interlace mode takes effect
- **WHEN** the interlace bit is changed
- **THEN** the next field uses the corresponding field-length behavior

### Requirement: GP0 VRAM-to-CPU read starts a transfer

The GPU SHALL decode `GP0(0xC0)` with a source coordinate and width/height
parameters, apply the documented copy-size masking, and prepare a read transfer
for the requested VRAM region.

#### Scenario: Sixteen-pixel read
- **WHEN** software sends `GP0(0xC0)` with source `(704, 468)` and size `16x1`
- **THEN** the GPU prepares 16 halfwords from that VRAM row for GPUREAD

#### Scenario: Zero size means maximum
- **WHEN** a read command supplies zero for a width or height field
- **THEN** that axis uses its documented maximum size

### Requirement: GPUREAD returns two halfwords per word

A 32-bit GPUREAD SHALL return the first VRAM halfword in bits 0-15 and the
second in bits 16-31, scanning the requested region in row-major order.

#### Scenario: Two pixels in one word
- **WHEN** a 2x1 read of VRAM pixels `A` then `B` is performed
- **THEN** the first 32-bit GPUREAD returns `A | (B << 16)`

#### Scenario: Odd pixel count
- **WHEN** a read covers an odd number of pixels
- **THEN** the final 32-bit word contains the last pixel in bits 0-15 and a padding halfword in bits 16-31

### Requirement: VRAM reads wrap at the edges

A read transfer SHALL wrap its source coordinates within the 1024x512 VRAM
without carrying from the X axis into the Y axis or from Y into X.

#### Scenario: Read past the right edge
- **WHEN** a read row extends past VRAM X=1023
- **THEN** the next halfword comes from X=0 on the same row

#### Scenario: Read past the bottom edge
- **WHEN** a read extends past VRAM Y=511
- **THEN** the next row comes from Y=0 without changing the X wrap behavior

### Requirement: RFFL tracks readback availability

The GPU SHALL set GPUSTAT bit 27 (RFFL) after accepting the `0xC0` parameters
and SHALL keep it set until all requested data words have been read. It SHALL
clear RFFL and restore GPUSTAT bit 26 (IDLE) after the final word.

#### Scenario: RFFL after command parameters
- **WHEN** the GPU accepts the `0xC0` source and size parameters
- **THEN** GPUSTAT bit 27 reads one and bit 26 reads zero

#### Scenario: RFFL clears after the last word
- **WHEN** the CPU reads the final data word
- **THEN** GPUSTAT bit 27 clears and bit 26 reads one

### Requirement: Reset aborts a pending read

A GP1 soft reset or command-buffer reset SHALL abandon any pending VRAM read,
clear RFFL, and restore the GPU to the idle command state.

#### Scenario: Reset during readback
- **WHEN** GP1(00) or GP1(01) is written while a read transfer is pending
- **THEN** the pending data is discarded, RFFL clears, and the next GP0 word starts a new command

### Requirement: Display area follows GP1 state

The GPU SHALL derive the active display rectangle from the `GP1(05)` start,
the `GP1(06)`/`GP1(08)` horizontal range and resolution, and the `GP1(07)`
vertical range.

#### Scenario: BIOS boot display
- **WHEN** the start is `(0, 241)`, the horizontal range is `X1=608`/`X2=3168` in 640-pixel mode, and the vertical range is `Y1=16`/`Y2=255`
- **THEN** the active display rectangle is 640x239 at VRAM `(0, 241)`

#### Scenario: 320-pixel mode
- **WHEN** the horizontal resolution is 320 pixels and the range spans 320 pixels
- **THEN** the derived width is 320

#### Scenario: Display start X is a halfword address
- **WHEN** `GP1(05)` sets the display start X to 512
- **THEN** the first displayed halfword is VRAM X=512, using the full 10-bit field, not X=256

### Requirement: 15bpp display pixels map to RGB555

Each 15bpp display pixel SHALL map its low 15 bits to 5-bit red, green, and
blue channels, with bit 15 not contributing to color.

#### Scenario: Display color mapping
- **WHEN** a VRAM halfword is displayed in 15bpp mode
- **THEN** bits 0-4 select red, bits 5-9 green, and bits 10-14 blue

### Requirement: Display scanout wraps at VRAM edges

Display coordinates SHALL wrap within the 1024x512 VRAM without carrying from
the X axis into the Y axis or from Y into X.

#### Scenario: Display start near the right edge
- **WHEN** the display start plus the visible width passes VRAM X=1023
- **THEN** the next pixel comes from X=0 on the same row

#### Scenario: Display start near the bottom edge
- **WHEN** the display area extends past VRAM Y=511
- **THEN** the next row comes from Y=0 with the same X wrapping

### Requirement: Display disable outputs black

When the display is disabled through GP1(03), the visible display output SHALL
be black rather than the contents of VRAM.

#### Scenario: Display off
- **WHEN** the display is disabled
- **THEN** the presented display image is black

### Requirement: GPU scanline clock follows the PAL line timing

The GPU SHALL advance one scanline per 2167.5 CPU cycles of emulated time while
PAL video mode is selected, using the PAL console clock.

#### Scenario: PAL line period
- **WHEN** PAL mode is selected and 2167.5 CPU cycles of emulated time elapse
- **THEN** the GPU scanline counter advances by one

#### Scenario: Mode change applies to subsequent scanlines
- **WHEN** `GP1(0x08)` changes the video mode while a field is running
- **THEN** later scanlines use the line period of the new mode no later than the next scanline

### Requirement: PAL field length follows the interlace mode

The GPU SHALL use 314 lines for a non-interlaced PAL field and SHALL alternate
313- and 312-line fields when 480i interlace is enabled.

#### Scenario: Non-interlaced PAL field length
- **WHEN** PAL mode has interlace disabled
- **THEN** every field is 314 lines

#### Scenario: Interlaced PAL field alternation
- **WHEN** PAL mode has interlace enabled
- **THEN** the long and short fields alternate between 313 and 312 lines

#### Scenario: PAL field wrap marks a frame boundary
- **WHEN** a 314-line PAL field reaches its last line
- **THEN** the scanline counter wraps to line zero and the field completes

### Requirement: PAL vertical range produces VBlank and IRQ0

The GPU SHALL treat a PAL field as in VBlank from `Y2` through `Y1` and SHALL
signal one IRQ0 when the scanline reaches `Y2`, including when `Y2` exceeds the
NTSC field length.

#### Scenario: PAL fullscreen VBlank window
- **WHEN** `Y1` is `0x13` and `Y2` is `0x133` in a 314-line PAL field
- **THEN** lines `0x133` through `313` and `0x00` through `0x12` are VBlank

#### Scenario: PAL IRQ0 at Y2
- **WHEN** the scanline reaches `Y2` in a PAL field
- **THEN** interrupt source 0 is requested and `I_STAT` bit 0 is set

#### Scenario: PAL Y2 beyond the NTSC field length
- **WHEN** PAL mode is selected and `Y2` is `0x133`
- **THEN** IRQ0 is still requested at line `0x133` instead of being suppressed

### Requirement: Frontend paces presentation to the emulated field duration

The interactive frontend SHALL delay consecutive frames toward the duration of
the completed emulated field, so monitor refresh is not the only rate control.
Headless runs and test runners SHALL run unpaced.

#### Scenario: PAL pacing
- **WHEN** a 314-line PAL field completes on a faster display
- **THEN** frames are presented at approximately 49.8 per second

#### Scenario: NTSC pacing
- **WHEN** a 263-line NTSC field completes on a faster display
- **THEN** frames are presented at approximately 59.8 per second

#### Scenario: Presentation overruns the field duration
- **WHEN** presenting a frame takes longer than the emulated field duration
- **THEN** the frontend presents the next frame without adding an extra delay

#### Scenario: Headless run is unpaced
- **WHEN** the machine runs without a frontend
- **THEN** frame boundaries do not introduce wall-clock delays

### Requirement: Display color depth follows GP1(08) bit 4

The GPU SHALL convert display pixels with the color depth selected by
`GP1(0x08)` bit 4: RGB555 for 15bpp and three VRAM bytes for 24bpp. A 24bpp
display SHALL present its pixel data instead of black.

#### Scenario: 24bpp display is not black
- **WHEN** `GP1(0x08)` selects 24bpp and the display is enabled
- **THEN** the presented pixels come from the 24bpp VRAM stream rather than black

#### Scenario: Color depth change applies to scanout
- **WHEN** `GP1(0x08)` changes the color depth
- **THEN** subsequent presentation uses the newly selected depth

#### Scenario: 15bpp remains RGB555
- **WHEN** `GP1(0x08)` selects 15bpp
- **THEN** pixels are still decoded as RGB555 with bit 15 ignored

### Requirement: 24bpp display pixels read three VRAM bytes

In 24bpp mode the GPU SHALL read three consecutive VRAM bytes per pixel in
red, green, blue order, with two pixels per three halfwords starting at the
display start halfword. The halfword index SHALL wrap at the VRAM row edge.

#### Scenario: First pixel at the display start
- **WHEN** a 24bpp display starts at halfword `N`
- **THEN** red is the low byte of halfword `N`, green its high byte, and blue the low byte of halfword `N+1`

#### Scenario: Second pixel shares halfwords
- **WHEN** the second 24bpp pixel is decoded
- **THEN** red is the high byte of halfword `N+1`, green the low byte of halfword `N+2`, and blue its high byte

#### Scenario: Pixel offset from the display start
- **WHEN** 24bpp pixel `p` is decoded
- **THEN** its first byte is at byte offset `3*p` from the start of the display start halfword

#### Scenario: Pixel at the VRAM row edge
- **WHEN** a 24bpp pixel needs bytes from the halfword after VRAM X=1023
- **THEN** the remaining bytes come from halfword X=0 on the same row

### Requirement: 480i scanout doubles the display height

When `GP1(0x08)` enables vertical interlace, the GPU SHALL derive the active
display area from twice the `GP1(0x07)` line count, starting at the `GP1(0x05)`
vertical coordinate. When interlace is disabled, the line count SHALL remain
`Y2 - Y1`. Both color depths SHALL scan the same doubled row count.

#### Scenario: Interlaced display area doubles
- **WHEN** `GP1(0x07)` selects `Y1=16`/`Y2=256` and `GP1(0x08)` enables vertical interlace
- **THEN** the active display area is 480 lines tall instead of 240

#### Scenario: Non-interlaced display area is unchanged
- **WHEN** `GP1(0x07)` selects `Y1=16`/`Y2=256` and vertical interlace is disabled
- **THEN** the active display area is 240 lines tall

#### Scenario: Doubled area wraps at the VRAM bottom
- **WHEN** a 480-line interlaced area starts at VRAM row 400
- **THEN** scanout reads rows 400 through 511 and then rows 0 through 367

#### Scenario: 24bpp interlaced scanout doubles rows
- **WHEN** 24bpp display is selected with vertical interlace enabled
- **THEN** the scanout covers the doubled row count with three VRAM bytes per pixel

### Requirement: Interlaced scanout presents the full frame

The GPU SHALL scan the full doubled display rectangle from the display start, so
a presented interlaced frame contains all 480 lines of the frame rather than one
field's 240 lines. The field that was not drawn most recently SHALL still be
read from VRAM.

#### Scenario: Static interlaced image is complete
- **WHEN** an interlaced image has content in rows 240 through 479 of its frame
- **THEN** the presented frame includes those rows instead of ending at row 239

#### Scenario: Alternating fields combine
- **WHEN** consecutive fields draw different rows of one interlaced frame
- **THEN** the presented frame shows the rows from both fields

### Requirement: Adjacent polygons leave no interior seam

The GPU SHALL write the pixel column at a polygon edge that lands exactly on an
integer, so two primitives that share that edge leave no gap through which the
cleared frame buffer shows.

#### Scenario: Shared exact edge

- **WHEN** two polygons meet along an edge whose position lands exactly on an integer column for a scanline
- **THEN** that column is written by at least one of them and the cleared background does not show through

#### Scenario: Exact right edge of a single polygon

- **WHEN** a polygon's right-descending edge lands exactly on an integer column
- **THEN** the column is still written, even though the shipped reference capture leaves it unwritten

### Requirement: Polygon texture coordinates are sampled at the pixel position

The GPU SHALL evaluate a textured polygon's interpolated texture coordinates at
the pixel's integer position, matching the rectangle path, and SHALL truncate the
result to the texel containing that position before applying the texture window.

#### Scenario: Scaled texture mapping

- **WHEN** a textured polygon maps more texture rows or columns than screen pixels, or fewer
- **THEN** each pixel samples the texel selected by the hardware reference image for that polygon

#### Scenario: Unscaled texture mapping

- **WHEN** a textured polygon maps exactly one texel per pixel
- **THEN** consecutive pixels sample consecutive texels with no shift relative to the rectangle path

#### Scenario: Transparent texel at a scaled edge

- **WHEN** a texture boundary falls inside a scaled textured polygon
- **THEN** the boundary is placed at the same pixel row or column as the hardware reference image

### Requirement: Textured spans advance shading for every pixel

The GPU SHALL advance Gouraud shading and texture stepping once per pixel of a
span, including pixels whose sampled texel is zero and are therefore left
unwritten.

#### Scenario: Transparent texel inside a Gouraud span

- **WHEN** a Gouraud textured span covers a zero texel between two drawn texels
- **THEN** the pixels after the zero texel use the colours they would have had if the texel had been drawn

### Requirement: Texture coordinate stepping follows the interpolation plane

The GPU SHALL select each pixel's texel from the same linear interpolation of the
vertex texture coordinates, so the selected texel at any pixel of a span is the
one that pixel's interpolated coordinate names.

#### Scenario: Long span

- **WHEN** a textured span is hundreds of pixels wide
- **THEN** its last pixels still sample the texels named by their interpolated coordinates rather than a neighbouring texel

#### Scenario: Steep texture gradient

- **WHEN** a polygon compresses many texels into one pixel step
- **THEN** the texel pattern across the span matches the hardware reference image without progressive drift

### Requirement: A Europe console starts the game in PAL mode

When a game starts on a machine whose console region is Europe, the GPU SHALL
enter PAL mode with the same state a `GP1(08)` write with bit 3 set produces:
PAL scanline timing, 314-line non-interlaced fields, and GPUSTAT bits 17-22
reflecting the PAL display mode. A later `GP1(08)` write SHALL replace that
mode.

#### Scenario: PAL field after startup

- **WHEN** a game starts on a Europe machine
- **THEN** from the next field boundary each field spans 314 lines and each line takes 2167.5 CPU cycles

#### Scenario: GPUSTAT reports the PAL mode

- **WHEN** software reads GPUSTAT after a game starts on a Europe machine
- **THEN** bits 17-22 report the PAL display mode selected by bit 3

#### Scenario: The game selects NTSC

- **WHEN** the game writes `GP1(08)` with bit 3 clear
- **THEN** subsequent fields span 263 lines and lines take 2152.5 CPU cycles

### Requirement: Texture sampling reads one texel

The GPU SHALL derive each textured pixel from the single texel selected by the
interpolated texture coordinate, after the texture window is applied. Filtering
SHALL NOT be part of the emulated sample.

#### Scenario: Default sampling is nearest
- **WHEN** a textured primitive is drawn
- **THEN** each pixel takes the colour of exactly one texel, and neighbouring texels contribute nothing

#### Scenario: A cut-out edge stays crisp
- **WHEN** a textured primitive's texel is transparent next to an opaque one
- **THEN** the transparent pixel is left unwritten, with no colour bled in from the opaque neighbour

#### Scenario: Filtering is opt-in
- **WHEN** the host presents the picture with a smoothing filter
- **THEN** the emulated frame buffer is unchanged and only the presented picture differs

### Requirement: Plain textured spans render identically through the specialized path

A textured span with no semi-transparency, dithering, mask check, mask set,
tracing, or raw modulation SHALL render the same pixels through the specialized
plain writer as through the generic span writer. The specialization SHALL be
bounded to the plain and generic forms on top of the existing bilinear and
texture-depth classes. `ps1_docs/gpu/render-polygon-commands.md`

#### Scenario: Plain 4-bit and 8-bit textures
- **WHEN** a textured polygon with a 4-bit or 8-bit page, Gouraud shading, and no optional span effects is drawn
- **THEN** every written pixel matches the GPU reference image and the generic writer

#### Scenario: Plain 16-bit texture
- **WHEN** a 16-bit textured polygon with no optional span effects is drawn
- **THEN** every written pixel matches the GPU reference image

#### Scenario: Effectful span keeps the generic path
- **WHEN** a textured span enables semi-transparency, dithering, mask check, mask set, tracing, or raw modulation
- **THEN** it uses the generic writer and still matches the corresponding reference image
