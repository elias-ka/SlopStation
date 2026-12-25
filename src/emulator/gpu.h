#pragma once

#include "base.h"
#include "execution_stats.h"
#include "raster.h"
#include "region.h"

#include <cstdio>

inline constexpr u32 GPU_VRAM_WIDTH = 1024;
inline constexpr u32 GPU_VRAM_HEIGHT = 512;
inline constexpr iz GPU_VRAM_PIXELS = (iz)GPU_VRAM_WIDTH * GPU_VRAM_HEIGHT;

// Largest GP0 rendering packet: a textured Gouraud quad carries 11 parameter
// words after the command word. ps1_docs/gpu/render-polygon-commands.md
inline constexpr iz GPU_GP0_MAX_PARAMS = 11;

// Line periods for a matched console/mode pair: NTSC mode on an NTSC console
// runs one scanline every 2152.5 CPU cycles, PAL mode on a PAL console every
// 2167.5. The clock keeps half-cycles so the .5 is not lost.
// ps1_docs/gpu/timings.md
inline constexpr u32 GPU_NTSC_LINE_HALF_CYCLES = 4305;
inline constexpr u32 GPU_PAL_LINE_HALF_CYCLES = 4335;
inline constexpr u32 GPU_NTSC_FIELD_LINES = 263;
inline constexpr u32 GPU_NTSC_INTERLACED_SHORT_LINES = 262;
inline constexpr u32 GPU_PAL_FIELD_LINES = 314;
inline constexpr u32 GPU_PAL_INTERLACED_LONG_LINES = 313;
inline constexpr u32 GPU_PAL_INTERLACED_SHORT_LINES = 312;

// CPU clock shared by NTSC and PAL consoles. ps1_docs/gpu/timings.md
inline constexpr u64 GPU_CPU_CLOCK_HZ = 33'868'800;

enum class GpuResult : u8 {
  Unknown,
  Pass,
  Fail,
};

// Host-side work counters for the GPU device path. They are plain adds on the
// command and transfer boundaries, not per-pixel work, so they can stay enabled
// on normal runs. The renderer change uses the same counters for its backend.
struct GpuStats {
  u64 command_words;
  u64 data_words;
  u64 primitives;
  u64 upload_pixels;
  u64 fill_pixels;
  u64 copy_pixels;
  u64 read_pixels;
  u64 display_pixels;
};

struct Gpu {
  u16* vram;
  // GPUSTAT stored bits; bits 25-28 (DREQ/IDLE/RFFL/WFEP) are derived at
  // read time in gpu_status_value and never stored.
  // ps1_docs/gpu/status-register.md
  union {
    u32 status;
    BitField<0, 4, u32> status_tpage_x;
    BitField<4, 1, u32> status_tpage_y;
    BitField<5, 2, u32> status_semi_mode;
    BitField<7, 2, u32> status_tex_colors;
    BitField<9, 1, u32> status_dither;
    BitField<10, 1, u32> status_dfe;
    BitField<11, 1, u32> status_mask_bit_set;
    BitField<12, 1, u32> status_mask_bit_check;
    BitField<13, 1, u32> status_interlace_field;
    BitField<16, 1, u32> status_hres2;
    BitField<17, 2, u32> status_hres;
    BitField<19, 1, u32> status_vres;
    BitField<20, 1, u32> status_pal;
    BitField<21, 1, u32> status_color24;
    BitField<22, 1, u32> status_interlace;
    BitField<23, 1, u32> status_display_disable;
    BitField<24, 1, u32> status_irq;
    BitField<29, 2, u32> status_dma_direction;
    BitField<31, 1, u32> status_row_parity;
  };

  // GP0 command intake. `gp0_command` keeps the full first word because the
  // low 24 bits carry color or a draw-state parameter.
  u32 gp0_command;
  u32 gp0_params[GPU_GP0_MAX_PARAMS];
  iz gp0_param_count;
  iz gp0_param_needed;

  // CPU-to-VRAM upload stream (GP0 0xA0).
  bool copy_active;
  u32 copy_x;
  u32 copy_y;
  u32 copy_w;
  u32 copy_h;
  u32 copy_pixels;
  u32 copy_cx;
  u32 copy_cy;
  u32 copy_remaining;
  // An odd-width row's first pixel is the high half of a word that also ends
  // the previous row; it is held until the next word arrives. GP1(01)/GP1(00)
  // end the transfer with that pixel left unwritten.
  u16 copy_hold;
  u32 copy_hold_x;
  u32 copy_hold_y;
  bool copy_hold_valid;
  // Unmasked, untagged, even-width transfers with no right-edge wrap move a
  // full word per pair through a linear destination cursor. The generic
  // cursor/hold state stays idle while this is active.
  bool copy_fast;
  u32 copy_fast_dst;
  u32 copy_fast_row_start;
  u32 copy_fast_row_pairs;
  u32 copy_fast_rows_left;

  // GP0 0x40-0x5F line/polyline stream.
  bool line_active;
  bool line_gouraud;
  bool line_semi;
  bool line_expect_color;
  bool line_has_prev;
  u32 line_prev_x;
  u32 line_prev_y;
  u32 line_prev_color;
  u32 line_color;

  // Draw state from GP0(E1h)..GP0(E6h).
  TpageBits tpage;
  TexWindowBits tex_window;
  s32 draw_area_left;
  s32 draw_area_top;
  s32 draw_area_right;
  s32 draw_area_bottom;
  s32 draw_offset_x;
  s32 draw_offset_y;
  bool mask_set;
  bool mask_check;
  // Cached rasterizer snapshot. The register-derived fields are rebuilt when
  // `raster_state_dirty` is set; the scanline-dependent fields and the tag
  // are refreshed on every access.
  RasterState raster_state;
  bool raster_state_dirty;

  // Display and DMA state. The display registers feed gpu_display_area;
  // the test harness also uses the start point to locate its reference image.
  u32 display_start_x;
  u32 display_start_y;
  u32 display_h_start;
  u32 display_h_end;
  u32 display_v_start;
  u32 display_v_end;
  // GP1(08h) display mode bits, mirrored into GPUSTAT bits 16-22.
  // ps1_docs/gpu/display-control-commands-gp1.md
  union {
    u32 display_mode;
    BitField<0, 2, u32> dm_hres;
    BitField<2, 1, u32> dm_vres;
    BitField<3, 1, u32> dm_pal;
    BitField<4, 1, u32> dm_color24;
    BitField<5, 1, u32> dm_interlace;
    BitField<6, 1, u32> dm_hres2;
  };
  u32 dma_direction;
  bool display_enabled;
  // GP1(09) VRAM size bit, latched but the 1 MB model is unchanged.
  bool vram_upper_enable;

  // NTSC scanline/field clock. ps1_docs/gpu/status-register.md
  u32 scanline;
  u32 hblank_count;
  u32 vblank_count;
  u32 field_lines;
  // Cached from the PAL/NTSC display mode; the per-step clock uses this
  // instead of re-evaluating the mode on every instruction.
  u32 line_half_cycles;
  bool long_field;
  bool vblank;
  // Set when the scanline wraps from the last line of a field to line 0.
  // Presentation waits on this; IRQ0 remains tied to the VBlank edge.
  bool frame_ready;
  u64 line_accumulator;

  // CPU half-cycles in the current field and in the field that last wrapped.
  // The frontend uses the completed field to pace presentation.
  u32 field_half_cycles;
  u32 last_field_half_cycles;

  // GP1(0x10) readback value, returned through GPUREAD while no VRAM
  // readback is active. ps1_docs/gpu/display-control-commands-gp1.md
  u32 info_latch;
  bool info_valid;

  // GP0(0x1F) interrupt request and its latched line state.
  bool irq_request;
  bool irq_line;

  // GP0(0xC0) VRAM-to-CPU readback. ps1_docs/gpu/memory-transfer-commands.md
  bool read_active;
  u32 read_x;
  u32 read_y;
  u32 read_w;
  u32 read_h;
  u32 read_count;
  u32 read_cx;
  u32 read_cy;
  u32 read_remaining;
  // Even-width reads with no right-edge wrap advance a linear VRAM cursor and
  // return one adjacent halfword pair per GPUREAD word without per-word masks.
  bool read_fast;
  u32 read_fast_index;
  u32 read_fast_row_pairs;
  u32 read_fast_rows_left;
  u32 read_fast_row_gap;

  // Optional command trace. Off by default; `pixel_tags` is one u16 per VRAM
  // pixel holding the ordinal of the command that last wrote it, so a suspect
  // pixel maps to exactly one line in `trace_file`. `field_index` counts
  // completed fields and selects the field whose tags get dumped.
  FILE* trace_file;
  u16* pixel_tags;
  u16* tag_snapshot;
  bool tag_ready;
  u32 prim_ordinal;
  u32 field_index;
  u32 trace_field;

  // Optional raster wall-time attribution. Null on normal runs.
  ExecutionStats* stats;

  // Host-side command and transfer work, independent of wall time. Display
  // row conversion takes a const Gpu, so the counters are mutable.
  mutable GpuStats gpu_stats;
};

// Active display rectangle derived from the GP1 display registers.
// ps1_docs/gpu/display-control-commands-gp1.md
struct GpuDisplayArea {
  u32 x;
  u32 y;
  // Filled in by gpu_display_area after the GP1 mode fields are decoded.
  u32 width{};
  u32 height{};
  bool enabled;
  bool bpp24;
};

void gpu_init(Gpu* gpu, u16* vram);
void gpu_reset(Gpu* gpu);
// Applies the console region's video standard through the GP1(08) mode bits.
// A Europe console selects PAL; America and Japan select NTSC.
void gpu_apply_region(Gpu* gpu, ConsoleRegion region);
u32 gpu_read(Gpu* gpu, u32 offset, u32 width);
void gpu_write(Gpu* gpu, u32 offset, u32 value, u32 width);
// Direct GP0 word entry for the DMA layer. It skips the bus register decode
// and device trace hooks; callers must only use it when those hooks are off.
void gpu_gp0_write(Gpu* gpu, u32 word);
// Batched GP0 entry for a contiguous DMA run. Upload data is copied a row at
// a time; non-upload words fall back to the ordinary command decoder.
void gpu_gp0_write_words(Gpu* gpu, u32 const* words, iz count);
// Batched GPUREAD entry for a contiguous DMA run. Emits the same words as
// `count` consecutive `gpu_read(gpu, 0, 4)` calls.
void gpu_gp0_read_words(Gpu* gpu, u32* out, iz count);
bool gpu_step(Gpu* gpu, u32 cpu_cycles);

// CPU cycles until the field wraps at scanline zero.
u32 gpu_next_field_cycles(Gpu const* gpu);
// CPU cycles until the next scanline boundary. Zero means the boundary is
// already due; callers should service the GPU before running more CPU.
u32 gpu_next_scanline_cycles(Gpu const* gpu);
// CPU cycles until the next guest-visible GPU boundary: next VBlank start or
// field wrap, or the next scanline when `need_hblank` is true because a timer
// consumes hblank events.
u32 gpu_next_deadline_cycles(Gpu const* gpu, bool need_hblank);
GpuResult gpu_scan_peterlemon(Gpu* gpu);

// Derives the visible rectangle from GP1(03), GP1(05)..GP1(08).
GpuDisplayArea gpu_display_area(Gpu const* gpu);

// Wall-clock duration of the field that last wrapped, in nanoseconds.
// Returns zero until the first field completes. ps1_docs/gpu/timings.md
u64 gpu_field_duration_ns(Gpu const* gpu);

// Converts one display pixel, relative to the rectangle's top-left, into
// 0xAARRGGBB using the active color depth. Wraps at the VRAM edges and returns
// black while the display is disabled.
// ps1_docs/gpu/video-memory-vram.md
u32 gpu_display_pixel(Gpu const* gpu, GpuDisplayArea const& area, u32 x, u32 y);

// Converts one display row to ARGB8888. The window uses this instead of a call
// per pixel so the colour-depth and enable decisions are hoisted out of the
// inner loop; `gpu_display_pixel` shares the same conversion.
void gpu_display_row(Gpu const* gpu, GpuDisplayArea const& area, u32 y,
                     u32* dst);
