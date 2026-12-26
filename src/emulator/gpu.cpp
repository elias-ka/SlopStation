#include "gpu.h"

#include "color.h"
#include "log.h"
#include "raster.h"

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

// GP0 command lengths, indexed by the 8-bit opcode. The rendering flags live in
// the opcode byte, so one table covers every polygon and rectangle variant.
// ps1_docs/gpu/render-polygon-commands.md
// ps1_docs/gpu/render-rectangle-commands.md
// ps1_docs/gpu/render-line-commands.md
// Opcode flag bits shared by polygon, line, and rectangle commands.
static constexpr u8 GP0_FLAG_RAW = 0x01;      // TGE
static constexpr u8 GP0_FLAG_SEMI = 0x02;     // ABE
static constexpr u8 GP0_FLAG_TEXTURED = 0x04; // TME
static constexpr u8 GP0_FLAG_QUAD = 0x08;    // quad / polyline / rectangle size
static constexpr u8 GP0_FLAG_GOURAUD = 0x10; // IIP

static constexpr u8 GP0_FILL_RECT = 0x02;
static constexpr u8 GP0_IRQ_REQUEST = 0x1F;
static constexpr u32 GPU_PARAM_MASK = 0xFFFFFFu;

static constexpr u32 GPUSTAT_DREQ = 1u << 25;
static constexpr u32 GPUSTAT_IDLE = 1u << 26;
static constexpr u32 GPUSTAT_RFFL = 1u << 27;
static constexpr u32 GPUSTAT_WFEP = 1u << 28;
static constexpr u32 GPUSTAT_DERIVED_MASK =
    GPUSTAT_DREQ | GPUSTAT_IDLE | GPUSTAT_RFFL | GPUSTAT_WFEP;
static constexpr u32 GPUSTAT_RESET = 0x14802000u;

static constexpr u32 GP1_DEFAULT_V_START = 0x10;
static constexpr u32 GP1_DEFAULT_V_END = 0x100;

// Transfer position/length layouts share the 10-bit X and 9-bit Y fields.
// ps1_docs/gpu/memory-transfer-commands.md
static constexpr u32 TRANSFER_WIDTH_MASK = 0x3FFu;
static constexpr u32 TRANSFER_HEIGHT_MASK = 0x1FFu;

// Memory-mapped register offsets inside the 8-byte GP0/GP1 port window.
static constexpr u32 GPU_PORT_GP0 = 0;
static constexpr u32 GPU_PORT_GP1 = 4;
static constexpr u32 GPU_PORT_WINDOW_SIZE = 8;

// GP1 command selectors. ps1_docs/gpu/display-control-commands-gp1.md
enum : u32 {
  GP1_CMD_RESET = 0x00,
  GP1_CMD_RESET_COMMAND_BUFFER = 0x01,
  GP1_CMD_ACK_IRQ = 0x02,
  GP1_CMD_DISPLAY_ENABLE = 0x03,
  GP1_CMD_DMA_DIRECTION = 0x04,
  GP1_CMD_DISPLAY_START = 0x05,
  GP1_CMD_HORIZONTAL_RANGE = 0x06,
  GP1_CMD_VERTICAL_RANGE = 0x07,
  GP1_CMD_DISPLAY_MODE = 0x08,
  GP1_CMD_VRAM_SIZE = 0x09,
};

// GP1(10h..1Fh) information selectors in the low 4 bits.
enum : u32 {
  GP1_INFO_TEX_WINDOW = 0x02,
  GP1_INFO_DRAW_AREA_LEFT_TOP = 0x03,
  GP1_INFO_DRAW_AREA_RIGHT_BOTTOM = 0x04,
  GP1_INFO_DRAW_OFFSET = 0x05,
  GP1_INFO_GPU_TYPE = 0x07,
  GP1_INFO_GPU_REVISION = 0x08,
};

static constexpr u32 GP1_INFO_COMMAND_MIN = 0x10;
static constexpr u32 GP1_INFO_COMMAND_MAX = 0x1F;
static constexpr u32 GP1_INFO_MIRROR_50 = 0x50;
static constexpr u32 GP1_INFO_MIRROR_90 = 0x90;
static constexpr u32 GP1_INFO_MIRROR_D0 = 0xD0;
static constexpr u32 GP1_GPU_TYPE_V2 = 2;
static constexpr u32 GP1_GPU_REVISION = 0;

static constexpr u32 DISPLAY_OPAQUE_ARGB = 0xFF000000u;
// Video clocks per pixel for the four HDS resolutions.
static constexpr u32 DISPLAY_CLOCKS_PER_PIXEL[4] = {10, 8, 5, 4};
static constexpr u32 DISPLAY_WIDTH_368 = 368;
static constexpr u32 DISPLAY_HEIGHT_240 = 240;
static constexpr u32 DISPLAY_HEIGHT_480 = 480;
static constexpr u32 DISPLAY_COORD_MASK = 0x3FFu;

// Polyline terminator encoding shared by both vertex halfwords.
// ps1_docs/gpu/render-line-commands.md
static constexpr u32 LINE_TERMINATOR_MASK = 0xF000F000u;
static constexpr u32 LINE_TERMINATOR = 0x50005000u;

// Bit 15 of a VRAM halfword is the mask bit and, for texels, the semi
// transparency flag. ps1_docs/gpu/rendering-attributes.md
static constexpr u16 VRAM_MASK_BIT = 0x8000u;

static constexpr u8 gp0_length_for_opcode(u8 opcode) {
  u32 code = (u32)opcode >> 5;

  if (code == 0) {
    return opcode == GP0_FILL_RECT ? 2 : 0;
  }
  if (code == 1) {
    u32 textured = (opcode & GP0_FLAG_TEXTURED) != 0;
    u32 quad = (opcode & GP0_FLAG_QUAD) != 0;
    u32 gouraud = (opcode & GP0_FLAG_GOURAUD) != 0;
    u32 verts = quad ? 4 : 3;
    return (u8)(verts * (1 + textured + gouraud) - gouraud);
  }
  if (code == 2) {
    return (opcode & GP0_FLAG_GOURAUD) ? 3 : 2;
  }
  if (code == 3) {
    u32 textured = (opcode & GP0_FLAG_TEXTURED) != 0;
    u32 size = ((u32)opcode >> 3) & 3;
    u32 variable = size == 0;
    return (u8)(1 + textured + variable);
  }
  return 0;
}

static_assert(gp0_length_for_opcode(0x20) == 3, "flat triangle");
static_assert(gp0_length_for_opcode(0x30) == 5, "Gouraud triangle");
static_assert(gp0_length_for_opcode(0x24) == 6, "textured triangle");
static_assert(gp0_length_for_opcode(0x3C) == 11, "textured Gouraud quad");
static_assert(gp0_length_for_opcode(0x60) == 2, "variable rectangle");
static_assert(gp0_length_for_opcode(0x64) == 3, "textured variable rectangle");

struct Gp0LengthTable {
  u8 length[256];

  constexpr Gp0LengthTable() {
    for (u32 i = 0; i < 256; i++) {
      length[i] = gp0_length_for_opcode((u8)i);
    }
  }
};

static constexpr Gp0LengthTable GP0_LENGTHS{};

static s32 sign_extend_11(u32 value) {
  u32 v = value & 0x7FF;
  return (s32)(v ^ 0x400) - 0x400;
}

// Wrapped VRAM halfword index for a full VRAM coordinate. Transfers and draws
// wrap both axes independently. ps1_docs/gpu/video-memory-vram.md
static inline iz vram_index(u32 x, u32 y) {
  return (iz)(y & (GPU_VRAM_HEIGHT - 1)) * GPU_VRAM_WIDTH +
         (x & (GPU_VRAM_WIDTH - 1));
}

// Pixel-tag ordinal stored in the trace buffer, saturated to 16 bits.
static inline u16 gpu_prim_tag(Gpu const* gpu) {
  return (u16)(gpu->prim_ordinal > 0xFFFFu ? 0xFFFFu : gpu->prim_ordinal);
}

static inline u32 tag_pair32(u16 tag) {
  u32 const value = tag;
  return value | (value << 16);
}

static inline void split_color(u32 rgb, u8* r, u8* g, u8* b) {
  Gp0WordBits color;
  color.value = rgb;
  *r = (u8)color.red;
  *g = (u8)color.green;
  *b = (u8)color.blue;
}

static inline void decode_transfer_position(u32 xy, u32* x, u32* y) {
  *x = xy & TRANSFER_WIDTH_MASK;
  *y = (xy >> 16) & TRANSFER_HEIGHT_MASK;
}

// Width and height are stored as N-1 in 10- and 9-bit fields, so zero encodes
// the field's full range (1024 wide, 512 high).
static inline u32 transfer_extent(u32 encoded, u32 mask) {
  return (((encoded & mask) - 1u) & mask) + 1u;
}

static inline void decode_transfer_dimensions(u32 wh, u32* w, u32* h) {
  *w = transfer_extent(wh, TRANSFER_WIDTH_MASK);
  *h = transfer_extent(wh >> 16, TRANSFER_HEIGHT_MASK);
}

// GP0 words written during a VRAM-to-CPU readback wait in a FIFO until the
// last GPUREAD word has been read. ps1_docs/gpu/status-register.md:160-168
// ps1_docs/gpu/memory-transfer-commands.md:58-61
// The FIFO lives outside Gpu so the generated debug-state struct layout stays
// unchanged.
static constexpr iz GPU_READBACK_FIFO_CAPACITY = 4096;
struct GpuReadbackFifo {
  Gpu* gpu = nullptr;
  u32 words[GPU_READBACK_FIFO_CAPACITY];
  iz count = 0;
  bool overflow = false;
};
static GpuReadbackFifo readback_fifo;

static void readback_fifo_clear(Gpu* gpu) {
  if (readback_fifo.gpu == gpu) {
    readback_fifo.count = 0;
    readback_fifo.overflow = false;
  }
}

static iz readback_fifo_count(Gpu const* gpu) {
  return readback_fifo.gpu == gpu ? readback_fifo.count : 0;
}

static void gp0_write(Gpu* gpu, u32 word);

static void readback_fifo_flush(Gpu* gpu) {
  if (readback_fifo.gpu != gpu || readback_fifo.count == 0) {
    return;
  }
  // Copy out before replaying: a queued GP0(C0) can arm a new readback and
  // start filling the FIFO again.
  u32 words[GPU_READBACK_FIFO_CAPACITY];
  iz const count = readback_fifo.count;
  mem_copy(words, readback_fifo.words, (iz)count * (iz)sizeof(u32));
  readback_fifo.count = 0;
  bool const overflow = readback_fifo.overflow;
  readback_fifo.overflow = false;
  for (iz i = 0; i < count; i++) {
    gp0_write(gpu, words[i]);
  }
  if (overflow) {
    LOG_WARNING(Gpu, "GP0 readback queue overflow; command words were dropped");
  }
}

static void readback_fifo_push(Gpu* gpu, u32 word) {
  if (readback_fifo.gpu != gpu) {
    readback_fifo.gpu = gpu;
    readback_fifo.count = 0;
    readback_fifo.overflow = false;
  }
  if (readback_fifo.count < GPU_READBACK_FIFO_CAPACITY) {
    readback_fifo.words[readback_fifo.count++] = word;
  } else if (!readback_fifo.overflow) {
    readback_fifo.overflow = true;
    LOG_WARNING(Gpu, "GP0 readback queue full; dropping command words");
  }
}

static void gpu_clear_state(Gpu* gpu) {
  u16* vram = gpu->vram;
  FILE* trace_file = gpu->trace_file;
  u16* pixel_tags = gpu->pixel_tags;
  u16* tag_snapshot = gpu->tag_snapshot;
  u32 field_index = gpu->field_index;
  u32 trace_field = gpu->trace_field;
  ExecutionStats* stats = gpu->stats;
  GpuStats gpu_stats = gpu->gpu_stats;
  readback_fifo_clear(gpu);
  mem_zero(gpu, (iz)sizeof(*gpu));
  gpu->vram = vram;
  // The trace and stats binding outlive a soft reset: a game resets the GPU
  // during boot.
  gpu->trace_file = trace_file;
  gpu->pixel_tags = pixel_tags;
  gpu->tag_snapshot = tag_snapshot;
  gpu->field_index = field_index;
  gpu->trace_field = trace_field;
  gpu->stats = stats;
  gpu->gpu_stats = gpu_stats;
  gpu->status = GPUSTAT_RESET;

  // GP1(00) display defaults: 256x240 NTSC, display off, Y1=0x10, Y2=0x100.
  // The field clock restarts at line 0, which lies inside the default VBlank.
  // ps1_docs/gpu/display-control-commands-gp1.md
  gpu->display_h_start = 0x200;
  gpu->display_h_end = 0xC00;
  gpu->display_v_start = GP1_DEFAULT_V_START;
  gpu->display_v_end = GP1_DEFAULT_V_END;
  gpu->display_mode = 0;
  gpu->scanline = 0;
  gpu->field_lines = GPU_NTSC_FIELD_LINES;
  gpu->line_half_cycles = GPU_NTSC_LINE_HALF_CYCLES;
  gpu->long_field = true;
  gpu->line_accumulator = 0;
  gpu->vblank = true;
  gpu->frame_ready = false;
  gpu->raster_state_dirty = true;
}

// ps1_docs/gpu/status-register.md:160-168
static bool gpu_packet_pending(Gpu const* gpu) {
  return gpu->gp0_param_needed != 0 || gpu->line_active ||
         readback_fifo_count(gpu) > 0;
}

// GPUSTAT ready, DREQ, and RFFL are derived from live state instead of being
// rewritten after every command word. The guest can only observe them through
// a GPUSTAT read, so computing them here is equivalent and keeps the command
// path free of a status update per word.
static u32 gpu_status_value(Gpu const* gpu) {
  bool const wfep = !gpu_packet_pending(gpu);
  bool const idle = wfep && !gpu->read_active && !gpu->copy_active;
  bool const rffl = gpu->read_active;
  u32 const direction = gpu->dma_direction & 3;
  bool const dreq =
      direction == 1 || (direction == 2 && wfep) || (direction == 3 && rffl);

  u32 status = gpu->status & ~GPUSTAT_DERIVED_MASK;
  if (dreq) {
    status |= GPUSTAT_DREQ;
  }
  if (idle) {
    status |= GPUSTAT_IDLE;
  }
  if (rffl) {
    status |= GPUSTAT_RFFL;
  }
  if (wfep) {
    status |= GPUSTAT_WFEP;
  }
  return status;
}

static void gpu_abort_read(Gpu* gpu) {
  gpu->read_active = false;
  gpu->read_fast = false;
  gpu->read_remaining = 0;
  readback_fifo_clear(gpu);
}

static void gpu_finish_read(Gpu* gpu) {
  gpu->read_active = false;
  gpu->read_fast = false;
  readback_fifo_flush(gpu);
}

static void begin_read(Gpu* gpu) {
  u32 wh = gpu->gp0_params[1];
  u32 w = 0;
  u32 h = 0;
  decode_transfer_dimensions(wh, &w, &h);
  decode_transfer_position(gpu->gp0_params[0], &gpu->read_x, &gpu->read_y);

  gpu->read_w = w;
  gpu->read_h = h;
  gpu->read_count = w * h;
  gpu->read_cx = 0;
  gpu->read_cy = 0;
  gpu->read_remaining = gpu->read_count;
  gpu->read_active = true;
  gpu->read_fast = (w & 1u) == 0 && gpu->read_x + w <= GPU_VRAM_WIDTH;
  if (gpu->read_fast) {
    gpu->read_fast_index = gpu->read_y * GPU_VRAM_WIDTH + gpu->read_x;
    gpu->read_fast_row_pairs = w >> 1;
    gpu->read_fast_rows_left = h;
    gpu->read_fast_row_gap = GPU_VRAM_WIDTH - w;
  }
  gpu->gpu_stats.read_pixels += (u64)w * (u64)h;
}

static u32 read_next_halfword(Gpu* gpu) {
  u32 x = gpu->read_x + gpu->read_cx;
  u32 y = gpu->read_y + gpu->read_cy;
  u32 value = gpu->vram[vram_index(x, y)];

  gpu->read_cx++;
  if (gpu->read_cx >= gpu->read_w) {
    gpu->read_cx = 0;
    gpu->read_cy++;
  }
  gpu->read_remaining--;
  return value;
}

// Advances the linear read cursor by `pairs` words, wrapping rows at the
// bottom VRAM edge and ending the transfer when the last row completes.
static void read_fast_advance(Gpu* gpu, u32 pairs) {
  gpu->read_fast_index += pairs * 2;
  gpu->read_remaining -= pairs * 2;
  gpu->read_fast_row_pairs -= pairs;
  if (gpu->read_fast_row_pairs == 0) {
    gpu->read_fast_rows_left--;
    if (gpu->read_fast_rows_left > 0) {
      u32 next = gpu->read_fast_index + gpu->read_fast_row_gap;
      if (next >= (u32)GPU_VRAM_PIXELS) {
        next -= (u32)GPU_VRAM_PIXELS;
      }
      gpu->read_fast_index = next;
      gpu->read_fast_row_pairs = gpu->read_w >> 1;
    }
  }
  if (gpu->read_remaining == 0) {
    gpu_finish_read(gpu);
  }
}

static inline u32 read_fast_word(Gpu* gpu) {
  u32 value;
  mem_copy(&value, &gpu->vram[gpu->read_fast_index], (iz)sizeof(value));
  read_fast_advance(gpu, 1);
  return value;
}

static u32 read_slow_word(Gpu* gpu) {
  u32 const low = read_next_halfword(gpu);
  u32 high = 0;
  if (gpu->read_remaining > 0) {
    high = read_next_halfword(gpu);
  } else {
    // Odd halfword counts get a padding halfword holding the VRAM pixel after
    // the last pixel of the last row. ps1_docs/gpu/memory-transfer-commands.md
    u32 const pad_x = (gpu->read_x + gpu->read_w) & (GPU_VRAM_WIDTH - 1u);
    u32 const pad_y =
        (gpu->read_y + gpu->read_h - 1u) & (GPU_VRAM_HEIGHT - 1u);
    high = gpu->vram[vram_index(pad_x, pad_y)];
  }
  if (gpu->read_remaining == 0) {
    gpu_finish_read(gpu);
  }
  return low | (high << 16);
}

static bool gpu_interlace_enabled(Gpu const* gpu) {
  return gpu->dm_interlace != 0;
}

// GP1(08) bit 3 selects NTSC (0) or PAL (1) video mode.
// ps1_docs/gpu/display-control-commands-gp1.md
static bool gpu_pal_mode(Gpu const* gpu) { return gpu->dm_pal != 0; }

// ps1_docs/gpu/timings.md
static u32 gpu_line_half_cycles(Gpu const* gpu) {
  return gpu_pal_mode(gpu) ? GPU_PAL_LINE_HALF_CYCLES
                           : GPU_NTSC_LINE_HALF_CYCLES;
}

// ps1_docs/gpu/timings.md: NTSC fields are 263 lines (263/262 interlaced),
// PAL fields 314 lines (313/312 interlaced).
static u32 gpu_field_lines_for(Gpu const* gpu, bool long_field) {
  bool pal = gpu_pal_mode(gpu);
  if (!gpu_interlace_enabled(gpu)) {
    return pal ? GPU_PAL_FIELD_LINES : GPU_NTSC_FIELD_LINES;
  }
  if (pal) {
    return long_field ? GPU_PAL_INTERLACED_LONG_LINES
                      : GPU_PAL_INTERLACED_SHORT_LINES;
  }
  return long_field ? GPU_NTSC_FIELD_LINES : GPU_NTSC_INTERLACED_SHORT_LINES;
}

// A Y2 past the field end suppresses the hardware VBlank IRQ, but software
// that programs an out-of-field display area still needs the field-boundary
// interrupt to advance its VSync counter. Clamp instead of suppressing.
static inline u32 gpu_vblank_end_line(Gpu const* gpu) {
  u32 y2 = gpu->display_v_end;
  return y2 >= gpu->field_lines ? gpu->field_lines - 1 : y2;
}

// VBlank starts at Y2 and ends at Y1. The normal display range has Y1 < Y2, so
// VBlank wraps across the field boundary.
// ps1_docs/gpu/display-control-commands-gp1.md
static bool gpu_in_vblank_at(Gpu const* gpu, u32 scanline) {
  u32 y1 = gpu->display_v_start;
  u32 y2 = gpu_vblank_end_line(gpu);
  if (y1 < y2) {
    return scanline >= y2 || scanline < y1;
  }
  return scanline >= y2 && scanline < y1;
}

static bool gpu_in_vblank(Gpu const* gpu) {
  return gpu_in_vblank_at(gpu, gpu->scanline);
}

// Bit 31 is the field/odd-line indicator and bit 13 distinguishes interlaced
// fields on a v2 GPU. Only those two bits are touched.
// ps1_docs/gpu/status-register.md
static void gpu_update_field_status(Gpu* gpu) {
  bool displayed = !gpu->vblank && gpu->scanline >= gpu->display_v_start &&
                   gpu->scanline < gpu->display_v_end;
  u32 bit31 = 0;
  u32 bit13 = 1;

  if (gpu_interlace_enabled(gpu)) {
    bit31 = gpu->long_field && displayed ? 1u : 0u;
    bit13 = gpu->long_field ? 1u : 0u;
  } else {
    // The scanout row advances with every line from the top of the active
    // picture, not only inside Y1..Y2. Software polls this bit to detect a
    // new line even when it programs an out-of-field display area.
    // ps1_docs/gpu/status-register.md, bit 31.
    u32 visible_lines = gpu->status_pal ? 256u : 240u;
    bit31 = gpu->scanline < visible_lines ? (gpu->scanline & 1u) : 0u;
    bit13 = 1;
  }

  gpu->status_row_parity = bit31;
  gpu->status_interlace_field = bit13;
}

static bool gpu_advance_scanline(Gpu* gpu, u32 line_half_cycles) {
  gpu->hblank_count++;
  gpu->field_half_cycles += line_half_cycles;
  u32 next = gpu->scanline + 1;
  if (next >= gpu->field_lines) {
    next = 0;
    // Presentation follows the field boundary, not VBlank: an out-of-range
    // Y2 suppresses IRQ0 but must not stop the picture.
    gpu->frame_ready = true;
    gpu->last_field_half_cycles = gpu->field_half_cycles;
    gpu->field_half_cycles = 0;
    if (gpu_interlace_enabled(gpu)) {
      gpu->long_field = !gpu->long_field;
      gpu->field_lines = gpu_field_lines_for(gpu, gpu->long_field);
    } else {
      gpu->long_field = true;
      gpu->field_lines = gpu_field_lines_for(gpu, true);
    }
  }
  gpu->scanline = next;
  if (next == 0) {
    gpu->field_index++;
    // Start the traced field from a clean slate so every tag written during
    // it maps to a command logged for that field, and freeze the tags when
    // that field ends.
    if (gpu->trace_file && gpu->pixel_tags) {
      if (gpu->field_index == gpu->trace_field) {
        gpu->prim_ordinal = 0;
        mem_zero(gpu->pixel_tags, GPU_VRAM_PIXELS * (iz)sizeof(u16));
      } else if (gpu->field_index == gpu->trace_field + 1 &&
                 gpu->tag_snapshot) {
        mem_copy(gpu->tag_snapshot, gpu->pixel_tags,
                 GPU_VRAM_PIXELS * (iz)sizeof(u16));
        gpu->tag_ready = true;
      }
    }
  }

  bool was_vblank = gpu->vblank;
  gpu->vblank = gpu_in_vblank(gpu);
  bool vblank_started = gpu->vblank && !was_vblank;
  if (vblank_started) {
    gpu->vblank_count++;
  }
  gpu_update_field_status(gpu);
  return vblank_started;
}

static inline void vram_put_index(Gpu* gpu, iz index, u16 color) {
  gpu->vram[index] = color;
  if (gpu->pixel_tags) {
    gpu->pixel_tags[index] = gpu_prim_tag(gpu);
  }
}

// CPU-to-VRAM and VRAM-to-VRAM transfers honour the mask bit per halfword;
// fills use the raw writer because they ignore the mask.
// ps1_docs/gpu/rendering-attributes.md
static void vram_put_transfer(Gpu* gpu, u32 x, u32 y, u16 color) {
  iz const index = vram_index(x, y);
  if (gpu->mask_check && (gpu->vram[index] & VRAM_MASK_BIT) != 0) {
    return;
  }
  if (gpu->mask_set) {
    color |= VRAM_MASK_BIT;
  }
  vram_put_index(gpu, index, color);
}

// Unmasked transfer writers: plain skips tag bookkeeping, tagged records it.
static inline void vram_put_transfer_plain(Gpu* gpu, u32 x, u32 y, u16 color) {
  gpu->vram[vram_index(x, y)] = color;
}

static inline void vram_put_transfer_tagged(Gpu* gpu, u32 x, u32 y, u16 color) {
  iz const index = vram_index(x, y);
  gpu->vram[index] = color;
  gpu->pixel_tags[index] = gpu_prim_tag(gpu);
}

static void flush_copy_hold(Gpu* gpu) {
  if (gpu->copy_hold_valid) {
    vram_put_transfer(gpu, gpu->copy_hold_x, gpu->copy_hold_y, gpu->copy_hold);
    gpu->copy_hold_valid = false;
  }
}

// Fills a 16-bit row segment, splitting at the VRAM right edge so the inner
// stores never need a per-pixel wrap. `x` may be a full VRAM coordinate; the
// helper masks it at each segment. Fills ignore the mask bit.
static void fill_row(u16* vram, u16* tags, u32 x, u32 w, u16 color, u16 tag) {
  u64 const color_pattern = (u64)color * 0x0001000100010001ull;
  u64 const tag_pattern = (u64)tag * 0x0001000100010001ull;

  while (w > 0) {
    u32 const x0 = x & (GPU_VRAM_WIDTH - 1);
    u32 run = w;
    if (run > GPU_VRAM_WIDTH - x0) {
      run = GPU_VRAM_WIDTH - x0;
    }

    u16* dst = vram + x0;
    u16* tag_dst = tags ? tags + x0 : nullptr;
    u32 i = 0;
    for (; i + 3 < run; i += 4) {
      mem_copy(dst + i, &color_pattern, (iz)sizeof(color_pattern));
      if (tag_dst) {
        mem_copy(tag_dst + i, &tag_pattern, (iz)sizeof(tag_pattern));
      }
    }
    for (; i < run; i++) {
      dst[i] = color;
      if (tag_dst) {
        tag_dst[i] = tag;
      }
    }

    w -= run;
    x += run;
  }
}

static void fill_rect(Gpu* gpu, u32 x, u32 y, u32 w, u32 h, u16 color) {
  // ps1_docs/gpu/memory-transfer-commands.md
  x &= GPU_VRAM_WIDTH - 16u;
  y &= GPU_VRAM_HEIGHT - 1u;
  w = ((w & TRANSFER_WIDTH_MASK) + 15u) & ~15u;
  h &= TRANSFER_HEIGHT_MASK;

  bool const dfe = gpu->status_dfe != 0;
  bool const interlace = gpu_interlace_enabled(gpu);
  u32 const field = (u32)gpu->status_row_parity;
  u16 const tag = gpu_prim_tag(gpu);

  for (u32 yy = 0; yy < h; yy++) {
    if (!dfe && interlace && ((y + yy) & 1u) == field) {
      continue;
    }
    u32 const row = (y + yy) & (GPU_VRAM_HEIGHT - 1);
    u16* row_vram = gpu->vram + (iz)row * GPU_VRAM_WIDTH;
    u16* row_tags =
        gpu->pixel_tags ? gpu->pixel_tags + (iz)row * GPU_VRAM_WIDTH : nullptr;
    fill_row(row_vram, row_tags, x, w, color, tag);
    gpu->gpu_stats.fill_pixels += w;
  }
}

static void begin_upload(Gpu* gpu) {
  u32 wh = gpu->gp0_params[1];
  u32 w = 0;
  u32 h = 0;
  decode_transfer_dimensions(wh, &w, &h);
  decode_transfer_position(gpu->gp0_params[0], &gpu->copy_x, &gpu->copy_y);

  gpu->copy_w = w;
  gpu->copy_h = h;
  gpu->copy_pixels = w * h;
  gpu->copy_cx = 0;
  gpu->copy_cy = 0;
  gpu->copy_remaining = gpu->copy_pixels;
  gpu->copy_hold_valid = false;
  gpu->copy_active = gpu->copy_pixels != 0;
  gpu->copy_fast = false;
  if (gpu->copy_active && (w & 1u) == 0 && gpu->copy_x + w <= GPU_VRAM_WIDTH &&
      !gpu->mask_check && !gpu->mask_set && gpu->pixel_tags == nullptr) {
    gpu->copy_fast = true;
    gpu->copy_fast_row_start = gpu->copy_y * GPU_VRAM_WIDTH + gpu->copy_x;
    gpu->copy_fast_dst = gpu->copy_fast_row_start;
    gpu->copy_fast_row_pairs = w >> 1;
    gpu->copy_fast_rows_left = h;
  }
  gpu->gpu_stats.upload_pixels += (u64)gpu->copy_pixels;
}

// Advances the linear upload cursor by `pairs` halfword pairs, wrapping rows
// at the bottom VRAM edge and ending the transfer when the last row completes.
static void upload_fast_advance(Gpu* gpu, u32 pairs) {
  gpu->copy_fast_dst += pairs * 2;
  gpu->copy_fast_row_pairs -= pairs;
  if (gpu->copy_fast_row_pairs != 0) {
    return;
  }
  gpu->copy_fast_rows_left--;
  if (gpu->copy_fast_rows_left == 0) {
    gpu->copy_active = false;
    gpu->copy_fast = false;
    return;
  }
  u32 next_row = gpu->copy_fast_row_start + GPU_VRAM_WIDTH;
  if (next_row >= (u32)GPU_VRAM_PIXELS) {
    next_row -= (u32)GPU_VRAM_PIXELS;
  }
  gpu->copy_fast_row_start = next_row;
  gpu->copy_fast_dst = next_row;
  gpu->copy_fast_row_pairs = gpu->copy_w >> 1;
}

static inline void copy_fast_word(Gpu* gpu, u32 word) {
  mem_copy(&gpu->vram[gpu->copy_fast_dst], &word, (iz)sizeof(word));
  upload_fast_advance(gpu, 1);
}

// Adjacent-pair fast path of the generic upload: both halfwords land in the
// same row at contiguous VRAM addresses, so one u32 store replaces two indexed
// halfword stores. No hold may be pending and the pair must stay in-row.
static bool copy_word_pair(Gpu* gpu, u32 word, bool unmasked) {
  if (!unmasked || gpu->copy_hold_valid || gpu->copy_remaining < 2 ||
      gpu->copy_cx + 1 >= gpu->copy_w) {
    return false;
  }
  u32 const px = gpu->copy_x + gpu->copy_cx;
  u32 const py = gpu->copy_y + gpu->copy_cy;
  if ((px & (GPU_VRAM_WIDTH - 1)) + 1 >= GPU_VRAM_WIDTH) {
    return false;
  }
  iz const index = vram_index(px, py);
  mem_copy(&gpu->vram[index], &word, (iz)sizeof(word));
  if (gpu->pixel_tags != nullptr) {
    u32 const tag_pair = tag_pair32(gpu_prim_tag(gpu));
    mem_copy(&gpu->pixel_tags[index], &tag_pair, (iz)sizeof(tag_pair));
  }
  gpu->copy_remaining -= 2;
  gpu->copy_cx += 2;
  if (gpu->copy_cx >= gpu->copy_w) {
    gpu->copy_cx = 0;
    gpu->copy_cy++;
  }
  if (gpu->copy_remaining == 0) {
    gpu->copy_active = false;
  }
  return true;
}

static void copy_word_halfwords(Gpu* gpu, u32 word, bool unmasked) {
  for (u32 i = 0; i < 2 && gpu->copy_remaining > 0; i++) {
    u32 const px = gpu->copy_x + gpu->copy_cx;
    u32 const py = gpu->copy_y + gpu->copy_cy;
    u16 const color = (u16)(i == 0 ? word : (word >> 16));

    // An odd-width row can end in the middle of a word. The halfword that
    // starts the next row is held until the following word arrives; ending
    // the transfer there with GP1(01) or GP1(00) leaves that pixel unwritten.
    // ps1_docs/gpu/memory-transfer-commands.md
    if (i == 1 && gpu->copy_cx == 0) {
      gpu->copy_hold = color;
      gpu->copy_hold_x = px;
      gpu->copy_hold_y = py;
      gpu->copy_hold_valid = true;
    } else {
      flush_copy_hold(gpu);
      if (unmasked && gpu->pixel_tags == nullptr) {
        vram_put_transfer_plain(gpu, px, py, color);
      } else if (unmasked) {
        vram_put_transfer_tagged(gpu, px, py, color);
      } else {
        vram_put_transfer(gpu, px, py, color);
      }
    }

    gpu->copy_remaining--;
    gpu->copy_cx++;
    if (gpu->copy_cx >= gpu->copy_w) {
      gpu->copy_cx = 0;
      gpu->copy_cy++;
    }
  }
  if (gpu->copy_remaining == 0) {
    gpu->copy_active = false;
  }
}

static void copy_word(Gpu* gpu, u32 word) {
  gpu->gpu_stats.data_words++;
  if (gpu->copy_fast) {
    copy_fast_word(gpu, word);
    return;
  }

  bool const unmasked = !gpu->mask_check && !gpu->mask_set;
  if (copy_word_pair(gpu, word, unmasked)) {
    return;
  }
  copy_word_halfwords(gpu, word, unmasked);
}

// Copies a contiguous row segment in forward pixel order. Used for overlap
// cases where a destination write can feed a later source read, and for the
// masked/tagged slow path.
static void copy_row_ordered(u16* dst, u16 const* src, u32 count,
                             bool mask_check, bool mask_set, u16* tags,
                             u16 tag) {
  for (u32 i = 0; i < count; i++) {
    u16 color = src[i];
    if (mask_check && (dst[i] & VRAM_MASK_BIT) != 0) {
      continue;
    }
    if (mask_set) {
      color |= VRAM_MASK_BIT;
    }
    dst[i] = color;
    if (tags != nullptr) {
      tags[i] = tag;
    }
  }
}

// Untagged masked copy over a contiguous row segment. When the destination
// does not overwrite source pixels that have not been read yet, the same
// per-halfword mask rules vectorize to eight pixels per SSE2 iteration.
static void copy_row_masked(u16* dst, u16 const* src, u32 count,
                            bool mask_check, bool mask_set) {
  u32 i = 0;
#if defined(_M_X64) || defined(__SSE2__)
  __m128i const zero = _mm_setzero_si128();
  __m128i const top = _mm_set1_epi16((short)0x8000u);
  for (; i + 8 <= count; i += 8) {
    __m128i s = _mm_loadu_si128((__m128i const*)(src + i));
    if (mask_set) {
      s = _mm_or_si128(s, top);
    }
    if (mask_check) {
      __m128i d = _mm_loadu_si128((__m128i const*)(dst + i));
      // Bit 15 is the sign bit: set means the existing pixel is protected.
      __m128i skip = _mm_cmplt_epi16(d, zero);
      s = _mm_or_si128(_mm_and_si128(skip, d), _mm_andnot_si128(skip, s));
    }
    _mm_storeu_si128((__m128i*)(dst + i), s);
  }
#endif
  for (; i < count; i++) {
    u16 color = src[i];
    if (mask_check && (dst[i] & VRAM_MASK_BIT) != 0) {
      continue;
    }
    if (mask_set) {
      color |= VRAM_MASK_BIT;
    }
    dst[i] = color;
  }
}

// Copies one contiguous source/destination segment. Vectorized paths require
// that a destination write cannot feed a source halfword that has not been
// read yet (`conflict`); otherwise the forward scalar order is preserved.
static void copy_segment(u16* dst, u16 const* src, u32 count, bool mask_check,
                         bool mask_set, u16* tags, u16 tag) {
  bool const unmasked = !mask_check && !mask_set;
  bool const conflict = dst > src && (iz)(dst - src) < (iz)count;
  if (!unmasked && tags == nullptr && !conflict) {
    copy_row_masked(dst, src, count, mask_check, mask_set);
    return;
  }
  if (unmasked && tags == nullptr && !conflict) {
    if (dst == src) {
      return;
    }
    bool const ranges_overlap = dst < src + count && src < dst + count;
    if (ranges_overlap) {
      mem_move(dst, src, (iz)count * (iz)sizeof(u16));
    } else {
      mem_copy(dst, src, (iz)count * (iz)sizeof(u16));
    }
    return;
  }
  copy_row_ordered(dst, src, count, mask_check, mask_set, tags, tag);
}

static void vram_copy_row_unwrapped(Gpu* gpu, u32 sx, u32 sy, u32 dx, u32 dy,
                                    u32 w, u32 h, bool mask_check,
                                    bool mask_set, u16* tags, u16 tag) {
  for (u32 y = 0; y < h; y++) {
    u16* row_dst = gpu->vram + (iz)(dy + y) * GPU_VRAM_WIDTH + dx;
    u16 const* row_src = gpu->vram + (iz)(sy + y) * GPU_VRAM_WIDTH + sx;
    u16* row_tags = tags ? tags + (iz)(dy + y) * GPU_VRAM_WIDTH + dx : nullptr;
    copy_segment(row_dst, row_src, w, mask_check, mask_set, row_tags, tag);
  }
}

static void vram_copy_row_wrapped(Gpu* gpu, u32 sx, u32 sy, u32 dx, u32 dy,
                                  u32 w, u32 h, bool mask_check, bool mask_set,
                                  u16* tags, u16 tag) {
  for (u32 y = 0; y < h; y++) {
    u32 const sy_row = (sy + y) & (GPU_VRAM_HEIGHT - 1);
    u32 const dy_row = (dy + y) & (GPU_VRAM_HEIGHT - 1);
    for (u32 pos = 0; pos < w;) {
      u32 const sx_col = (sx + pos) & (GPU_VRAM_WIDTH - 1);
      u32 const dx_col = (dx + pos) & (GPU_VRAM_WIDTH - 1);
      u32 run = w - pos;
      if (run > GPU_VRAM_WIDTH - sx_col) {
        run = GPU_VRAM_WIDTH - sx_col;
      }
      if (run > GPU_VRAM_WIDTH - dx_col) {
        run = GPU_VRAM_WIDTH - dx_col;
      }
      u16* row_dst = gpu->vram + (iz)dy_row * GPU_VRAM_WIDTH + dx_col;
      u16 const* row_src = gpu->vram + (iz)sy_row * GPU_VRAM_WIDTH + sx_col;
      u16* row_tags =
          tags ? tags + (iz)dy_row * GPU_VRAM_WIDTH + dx_col : nullptr;
      copy_segment(row_dst, row_src, run, mask_check, mask_set, row_tags, tag);
      pos += run;
    }
  }
}

static void vram_copy(Gpu* gpu) {
  u32 sx = 0;
  u32 sy = 0;
  u32 dx = 0;
  u32 dy = 0;
  u32 w = 0;
  u32 h = 0;
  decode_transfer_position(gpu->gp0_params[0], &sx, &sy);
  decode_transfer_position(gpu->gp0_params[1], &dx, &dy);
  decode_transfer_dimensions(gpu->gp0_params[2], &w, &h);

  gpu->gpu_stats.copy_pixels += (u64)w * (u64)h;

  bool const mask_check = gpu->mask_check;
  bool const mask_set = gpu->mask_set;
  bool const unmasked = !mask_check && !mask_set;
  u16* const tags = gpu->pixel_tags;
  u16 const tag = gpu_prim_tag(gpu);

  // A forward row-major copy is observable when the regions overlap, and the
  // mask bit is a per-halfword read/write. The plain row-copy path stays
  // limited to a non-wrapping, disjoint, unmasked, untagged copy.
  // ps1_docs/gpu/memory-transfer-commands.md
  bool const no_wrap = sx + w <= GPU_VRAM_WIDTH && dx + w <= GPU_VRAM_WIDTH &&
                       sy + h <= GPU_VRAM_HEIGHT && dy + h <= GPU_VRAM_HEIGHT;
  bool const overlap = sx < dx + w && dx < sx + w && sy < dy + h && dy < sy + h;

  if (no_wrap && unmasked && tags == nullptr && !overlap) {
    for (u32 y = 0; y < h; y++) {
      mem_copy(gpu->vram + (iz)(dy + y) * GPU_VRAM_WIDTH + dx,
               gpu->vram + (iz)(sy + y) * GPU_VRAM_WIDTH + sx,
               (iz)w * (iz)sizeof(u16));
    }
    return;
  }
  if (no_wrap) {
    vram_copy_row_unwrapped(gpu, sx, sy, dx, dy, w, h, mask_check, mask_set,
                            tags, tag);
    return;
  }
  vram_copy_row_wrapped(gpu, sx, sy, dx, dy, w, h, mask_check, mask_set, tags,
                        tag);
}

static RasterState const* gpu_current_raster_state(Gpu* gpu) {
  RasterState* state = &gpu->raster_state;
  if (gpu->raster_state_dirty) {
    state->tpage.value = gpu->tpage.value;
    state->tex_window.value = gpu->tex_window.value;
    state->offset_x = gpu->draw_offset_x;
    state->offset_y = gpu->draw_offset_y;
    state->area_left = gpu->draw_area_left;
    state->area_top = gpu->draw_area_top;
    state->area_right = gpu->draw_area_right;
    state->area_bottom = gpu->draw_area_bottom;
    state->mask_set = gpu->mask_set ? 1 : 0;
    state->mask_check = gpu->mask_check ? 1 : 0;
    state->scalar_reference = 0;
    gpu->raster_state_dirty = false;
  }

  // These change with the field clock or the command trace, not with the
  // draw-state registers.
  state->dfe = (u8)gpu->status_dfe;
  state->interlace = gpu_interlace_enabled(gpu) ? 1 : 0;
  state->field_bit = (u8)gpu->status_row_parity;
  state->tags = gpu->pixel_tags;
  state->tag = gpu_prim_tag(gpu);
  return state;
}

// Logs one GP0 command and assigns it the ordinal that per-pixel tags store.
// Called before the command is decoded, so the rasterizer tags its pixels with
// the ordinal of the command they came from.
// Trace format is "field ordinal opcode params...".
static void trace_command(Gpu* gpu, u8 opcode, u32 color, u32 const* params,
                          iz count) {
  if (!gpu->trace_file || gpu->field_index != gpu->trace_field) {
    return;
  }
  gpu->prim_ordinal++;
  std::fprintf(gpu->trace_file, "%u %u %02X %06X", gpu->field_index,
               gpu->prim_ordinal, opcode, color & GPU_PARAM_MASK);
  for (iz i = 0; i < count; i++) {
    std::fprintf(gpu->trace_file, " %08X", params[i]);
  }
  std::fputc('\n', gpu->trace_file);
  std::fflush(gpu->trace_file);
}

static void raster_draw_timed(Gpu* gpu, RasterState const* state,
                              RasterPrim const* prim) {
  ExecutionStats* stats = gpu->stats;
  u64 start = stats ? stats->now_ticks() : 0;
  raster_draw(gpu->vram, state, prim);
  if (stats) {
    stats->raster_ticks += stats->now_ticks() - start;
  }
}

static void raster_draw_line_timed(Gpu* gpu, RasterState const* state, s32 x0,
                                   s32 y0, s32 x1, s32 y1, u32 color0,
                                   u32 color1, bool gouraud, bool semi) {
  ExecutionStats* stats = gpu->stats;
  u64 start = stats ? stats->now_ticks() : 0;
  raster_draw_line(gpu->vram, state, x0, y0, x1, y1, color0, color1, gouraud,
                   semi);
  if (stats) {
    stats->raster_ticks += stats->now_ticks() - start;
  }
}

static void decode_polygon(Gpu* gpu, u8 opcode) {
  gpu->gpu_stats.primitives++;
  bool textured = (opcode & GP0_FLAG_TEXTURED) != 0;
  bool gouraud = (opcode & GP0_FLAG_GOURAUD) != 0;
  bool quad = (opcode & GP0_FLAG_QUAD) != 0;

  RasterPrim prim{};
  prim.kind = quad ? PrimKind::Quad : PrimKind::Triangle;
  prim.count = quad ? 4 : 3;
  if (textured) {
    prim.flags |= PRIM_TEXTURED;
  }
  if (opcode & GP0_FLAG_RAW) {
    prim.flags |= PRIM_RAW;
  }
  if (opcode & GP0_FLAG_SEMI) {
    prim.flags |= PRIM_SEMI;
  }
  if (gouraud) {
    prim.flags |= PRIM_GOURAUD;
  }

  u32 command_color = gpu->gp0_command & GPU_PARAM_MASK;
  iz p = 0;

  for (u32 i = 0; i < prim.count; i++) {
    u32 color = command_color;
    if (gouraud && i > 0) {
      color = gpu->gp0_params[p++];
    }

    RasterVertex* v = &prim.verts[i];
    split_color(color, &v->r, &v->g, &v->b);

    VertexWordBits xy_bits;
    xy_bits.value = gpu->gp0_params[p++];
    v->x = xy_bits.x;
    v->y = xy_bits.y;

    if (textured) {
      u32 uv = gpu->gp0_params[p++];
      v->u = (u8)(uv & 0xFF);
      v->v = (u8)((uv >> 8) & 0xFF);
      if (i == 0) {
        prim.clut = (u16)(uv >> 16);
      }
      if (i == 1) {
        prim.tpage = (u16)(uv >> 16);
      }
    }
  }

  RasterState const* state = gpu_current_raster_state(gpu);
  raster_draw_timed(gpu, state, &prim);
}

static void decode_rect(Gpu* gpu, u8 opcode) {
  gpu->gpu_stats.primitives++;
  bool textured = (opcode & GP0_FLAG_TEXTURED) != 0;
  bool raw = (opcode & GP0_FLAG_RAW) != 0;
  bool semi = (opcode & GP0_FLAG_SEMI) != 0;
  u32 size = ((u32)opcode >> 3) & 3;

  RasterPrim prim{};
  prim.kind = PrimKind::Rect;
  prim.count = 1;
  if (textured) {
    prim.flags |= PRIM_TEXTURED;
  }
  if (raw) {
    prim.flags |= PRIM_RAW;
  }
  if (semi) {
    prim.flags |= PRIM_SEMI;
  }
  if (gpu->tpage.flip_x) {
    prim.flags |= PRIM_FLIP_X;
  }
  if (gpu->tpage.flip_y) {
    prim.flags |= PRIM_FLIP_Y;
  }

  RasterVertex* v = &prim.verts[0];
  split_color(gpu->gp0_command & GPU_PARAM_MASK, &v->r, &v->g, &v->b);

  VertexWordBits xy_bits;
  xy_bits.value = gpu->gp0_params[0];
  v->x = xy_bits.x;
  v->y = xy_bits.y;

  iz p = 1;
  if (textured) {
    u32 uv = gpu->gp0_params[p++];
    v->u = (u8)(uv & 0xFF);
    v->v = (u8)((uv >> 8) & 0xFF);
    prim.clut = (u16)(uv >> 16);
  }

  u32 w = 1;
  u32 h = 1;
  if (size == 0) {
    u32 wh = gpu->gp0_params[p++];
    w = wh & TRANSFER_WIDTH_MASK;
    h = (wh >> 16) & TRANSFER_HEIGHT_MASK;
  } else if (size == 2) {
    w = 8;
    h = 8;
  } else if (size == 3) {
    w = 16;
    h = 16;
  }

  prim.size_x = (u16)w;
  prim.size_y = (u16)h;

  raster_draw_timed(gpu, gpu_current_raster_state(gpu), &prim);
}

static void apply_draw_state(Gpu* gpu, u32 opcode) {
  u32 param = gpu->gp0_command & GPU_PARAM_MASK;

  switch (opcode) {
  case 0xE1:
    gpu->tpage.value = param;
    gpu->status = (gpu->status & ~0x7FFu) | (param & 0x7FFu);
    break;
  case 0xE2:
    gpu->tex_window.value = param & 0xFFFFF;
    break;
  case 0xE3:
    gpu->draw_area_left = (s32)(param & 0x3FF);
    gpu->draw_area_top = (s32)((param >> 10) & 0x1FF);
    break;
  case 0xE4:
    gpu->draw_area_right = (s32)(param & 0x3FF);
    gpu->draw_area_bottom = (s32)((param >> 10) & 0x1FF);
    break;
  case 0xE5:
    gpu->draw_offset_x = sign_extend_11(param & 0x7FF);
    gpu->draw_offset_y = sign_extend_11((param >> 11) & 0x7FF);
    break;
  case 0xE6:
    gpu->mask_set = (param & 1) != 0;
    gpu->mask_check = (param & 2) != 0;
    gpu->status_mask_bit_set = gpu->mask_set ? 1u : 0u;
    gpu->status_mask_bit_check = gpu->mask_check ? 1u : 0u;
    break;
  default:
    break;
  }
  if (opcode >= 0xE1 && opcode <= 0xE6) {
    gpu->raster_state_dirty = true;
  }
}

static void draw_line_segment(Gpu* gpu, s32 x0, s32 y0, s32 x1, s32 y1,
                              u32 color0, u32 color1, bool gouraud, bool semi) {
  gpu->gpu_stats.primitives++;
  raster_draw_line_timed(gpu, gpu_current_raster_state(gpu), x0, y0, x1, y1,
                         color0, color1, gouraud, semi);
}

static void decode_line(Gpu* gpu, u8 opcode) {
  bool gouraud = (opcode & GP0_FLAG_GOURAUD) != 0;
  bool semi = (opcode & GP0_FLAG_SEMI) != 0;
  u32 color0 = gpu->gp0_command & GPU_PARAM_MASK;
  VertexWordBits xy0_bits;
  xy0_bits.value = gpu->gp0_params[0];
  s32 x0 = xy0_bits.x;
  s32 y0 = xy0_bits.y;

  iz p = 1;
  u32 color1 = color0;
  if (gouraud) {
    color1 = gpu->gp0_params[p++];
  }
  VertexWordBits xy1_bits;
  xy1_bits.value = gpu->gp0_params[p];
  s32 x1 = xy1_bits.x;
  s32 y1 = xy1_bits.y;
  draw_line_segment(gpu, x0, y0, x1, y1, color0, color1, gouraud, semi);
}

static void gp0_finalize(Gpu* gpu) {
  u8 opcode = (u8)(gpu->gp0_command >> 24);
  u32 code = (u32)opcode >> 5;

  trace_command(gpu, opcode, gpu->gp0_command, gpu->gp0_params,
                gpu->gp0_param_count);

  switch (code) {
  case 0:
    if (opcode == GP0_FILL_RECT) {
      u32 xy = gpu->gp0_params[0];
      u32 wh = gpu->gp0_params[1];
      fill_rect(gpu, xy & 0xFFFF, xy >> 16, wh & 0xFFFF, wh >> 16,
                color_15(gpu->gp0_command & GPU_PARAM_MASK));
    } else if (opcode == GP0_IRQ_REQUEST) {
      // ps1_docs/gpu/status-register.md: GP0(1Fh) requests IRQ1.
      gpu->irq_request = true;
      gpu->status_irq = 1;
    }
    break;
  case 1:
    decode_polygon(gpu, opcode);
    break;
  case 2:
    decode_line(gpu, opcode);
    break;
  case 3:
    decode_rect(gpu, opcode);
    break;
  case 4:
    vram_copy(gpu);
    break;
  case 5:
    begin_upload(gpu);
    break;
  case 6:
    begin_read(gpu);
    break;
  case 7:
    apply_draw_state(gpu, opcode);
    break;
  }
}

static void gp0_start(Gpu* gpu, u32 word) {
  gpu->gpu_stats.command_words++;
  u8 opcode = (u8)(word >> 24);
  u32 code = (u32)opcode >> 5;

  gpu->gp0_command = word;
  gpu->gp0_param_count = 0;
  gpu->gp0_param_needed = 0;

  if (code == 4) {
    gpu->gp0_param_needed = 3; // VRAM-to-VRAM copy
    return;
  }
  if (code == 5) {
    gpu->gp0_param_needed = 2; // CPU-to-VRAM upload header
    return;
  }
  if (code == 6) {
    gpu->gp0_param_needed = 2; // VRAM-to-CPU readback header
    return;
  }
  if (code == 2 && (opcode & GP0_FLAG_QUAD)) {
    gpu->line_active = true;
    gpu->line_gouraud = (opcode & GP0_FLAG_GOURAUD) != 0;
    gpu->line_semi = (opcode & GP0_FLAG_SEMI) != 0;
    gpu->line_expect_color = false;
    gpu->line_has_prev = false;
    gpu->line_color = word & GPU_PARAM_MASK;
    trace_command(gpu, opcode, word, nullptr, 0);
    return;
  }

  u8 length = GP0_LENGTHS.length[opcode];
  gpu->gp0_param_needed = length;
  if (length == 0) {
    gp0_finalize(gpu);
  }
}

static void line_word(Gpu* gpu, u32 word) {
  gpu->gpu_stats.data_words++;
  // The terminator is the first word of a vertex (the color word when
  // Gouraud is enabled). ps1_docs/gpu/render-line-commands.md
  if ((word & LINE_TERMINATOR_MASK) == LINE_TERMINATOR) {
    gpu->line_active = false;
    return;
  }

  if (gpu->line_gouraud && gpu->line_expect_color) {
    gpu->line_color = word & GPU_PARAM_MASK;
    gpu->line_expect_color = false;
    return;
  }

  s32 x = sign_extend_11(word & 0xFFFF);
  s32 y = sign_extend_11(word >> 16);
  if (gpu->line_has_prev) {
    u32 segment[2] = {(gpu->line_prev_y << 16) | (gpu->line_prev_x & 0xFFFF),
                      word};
    trace_command(gpu, gpu->line_gouraud ? 0x50 : 0x40, gpu->line_color,
                  segment, 2);
    draw_line_segment(gpu, (s32)gpu->line_prev_x, (s32)gpu->line_prev_y, x, y,
                      gpu->line_prev_color, gpu->line_color, gpu->line_gouraud,
                      gpu->line_semi);
  }
  gpu->line_prev_x = (u32)x;
  gpu->line_prev_y = (u32)y;
  gpu->line_prev_color = gpu->line_color;
  gpu->line_has_prev = true;
  if (gpu->line_gouraud) {
    gpu->line_expect_color = true;
  }
}

static void gp0_write(Gpu* gpu, u32 word) {
  if (gpu->read_active) {
    // ps1_docs/gpu/status-register.md:160-168
    readback_fifo_push(gpu, word);
    return;
  }
  if (gpu->copy_active) {
    copy_word(gpu, word);
  } else if (gpu->line_active) {
    line_word(gpu, word);
  } else if (gpu->gp0_param_needed == 0) {
    gp0_start(gpu, word);
  } else {
    gpu->gpu_stats.data_words++;
    if (gpu->gp0_param_count < GPU_GP0_MAX_PARAMS) {
      gpu->gp0_params[gpu->gp0_param_count++] = word;
    }

    if (gpu->gp0_param_count == gpu->gp0_param_needed) {
      gp0_finalize(gpu);
      gpu->gp0_param_needed = 0;
    }
  }
}

// GP1(10h..1Fh) reads GPU state through GPUREAD.
// ps1_docs/gpu/display-control-commands-gp1.md
static void gp1_read_info(Gpu* gpu, u32 word) {
  u32 sub = word & 0x0Fu;
  u32 value = 0;
  switch (sub) {
  case GP1_INFO_TEX_WINDOW:
    value = gpu->tex_window.value & 0xFFFFF;
    break;
  case GP1_INFO_DRAW_AREA_LEFT_TOP:
    value = ((u32)gpu->draw_area_left & 0x3FF) |
            (((u32)gpu->draw_area_top & 0x3FF) << 10);
    break;
  case GP1_INFO_DRAW_AREA_RIGHT_BOTTOM:
    value = ((u32)gpu->draw_area_right & 0x3FF) |
            (((u32)gpu->draw_area_bottom & 0x3FF) << 10);
    break;
  case GP1_INFO_DRAW_OFFSET:
    value = ((u32)gpu->draw_offset_x & 0x7FF) |
            (((u32)gpu->draw_offset_y & 0x7FF) << 11);
    break;
  case GP1_INFO_GPU_TYPE:
    value = GP1_GPU_TYPE_V2;
    break;
  case GP1_INFO_GPU_REVISION:
    value = GP1_GPU_REVISION;
    break;
  default:
    return;
  }
  gpu->info_latch = value;
  gpu->info_valid = true;
}

// Latches GP1(08) display mode and mirrors it into GPUSTAT bits 16-22. Shared
// by the command handler and the console-region startup so the two cannot
// drift. ps1_docs/gpu/display-control-commands-gp1.md
static void gpu_apply_display_mode(Gpu* gpu, u32 mode) {
  gpu->display_mode = mode;
  gpu->line_half_cycles = gpu_line_half_cycles(gpu);
  gpu->status_hres2 = (u32)gpu->dm_hres2;
  gpu->status_hres = (u32)gpu->dm_hres;
  gpu->status_vres = (u32)gpu->dm_vres;
  gpu->status_pal = (u32)gpu->dm_pal;
  gpu->status_color24 = (u32)gpu->dm_color24;
  gpu->status_interlace = (u32)gpu->dm_interlace;
}

// A Europe console powers up in PAL; the BIOS would normally set it before the
// shell. The field length is recomputed at the next field wrap, matching a
// GP1(08) write. ps1_docs/gpu/timings.md
void gpu_apply_region(Gpu* gpu, ConsoleRegion region) {
  DCHECK(gpu);
  u32 mode = gpu->display_mode & ~(1u << 3); // GP1(08) bit 3: NTSC/PAL
  if (region == ConsoleRegion::Europe) {
    mode |= 1u << 3;
  }
  gpu_apply_display_mode(gpu, mode);
}

// GP1(05h)..GP1(07h) display-range parameter layouts; overlapping fields
// belong to different commands. ps1_docs/gpu/display-control-commands-gp1.md
union Gp1ParamBits {
  u32 value;
  // GP1(05h): X is a 10-bit halfword address in bits 0-9; Y is bits 10-18
  // (bits 10-19 on a 2 MB v2 GPU, beyond this 1 MB model's range).
  // ps1_docs/gpu/display-control-commands-gp1.md
  BitField<0, 10, u32> display_start_x;
  BitField<10, 9, u32> display_start_y;
  BitField<0, 12, u32> display_h_start;
  BitField<12, 12, u32> display_h_end;
  BitField<0, 10, u32> display_v_start;
  BitField<10, 10, u32> display_v_end;
};

static void gp1_write_command(Gpu* gpu, u32 command, u32 param) {
  Gp1ParamBits param_bits;
  param_bits.value = param;
  switch (command) {
  case GP1_CMD_RESET:
    gpu_clear_state(gpu);
    break;
  case GP1_CMD_RESET_COMMAND_BUFFER:
    gpu->gp0_param_count = 0;
    gpu->gp0_param_needed = 0;
    gpu->line_active = false;
    // The row-straddling halfword of an odd-width upload stays unwritten when
    // GP1(01h) or GP1(00h) ends the transfer.
    // ps1_docs/gpu/memory-transfer-commands.md
    gpu->copy_hold_valid = false;
    gpu->copy_active = false;
    gpu->copy_fast = false;
    gpu->copy_remaining = 0;
    gpu->copy_cx = 0;
    gpu->copy_cy = 0;
    gpu_abort_read(gpu);
    break;
  case GP1_CMD_ACK_IRQ:
    gpu->irq_request = false;
    gpu->status_irq = 0;
    break;
  case GP1_CMD_DISPLAY_ENABLE: {
    bool disabled = (param & 1) != 0;
    gpu->display_enabled = !disabled;
    gpu->status_display_disable = disabled ? 1u : 0u;
    break;
  }
  case GP1_CMD_DMA_DIRECTION:
    gpu->dma_direction = param & 3;
    gpu->status_dma_direction = param & 3u;
    break;
  case GP1_CMD_DISPLAY_START:
    gpu->display_start_x = param_bits.display_start_x;
    gpu->display_start_y = param_bits.display_start_y;
    break;
  case GP1_CMD_HORIZONTAL_RANGE:
    gpu->display_h_start = param_bits.display_h_start;
    gpu->display_h_end = param_bits.display_h_end;
    break;
  case GP1_CMD_VERTICAL_RANGE:
    gpu->display_v_start = param_bits.display_v_start;
    gpu->display_v_end = param_bits.display_v_end;
    break;
  case GP1_CMD_DISPLAY_MODE: {
    gpu_apply_display_mode(gpu, param & 0xFF);
    break;
  }
  case GP1_CMD_VRAM_SIZE:
    // The upper-VRAM bit is accepted; the 1 MB model does not change.
    gpu->vram_upper_enable = (param & 1) != 0;
    break;
  }
}

static void gp1_write(Gpu* gpu, u32 word) {
  u32 command = (word >> 24) & 0xFF;
  bool is_info =
      (command >= GP1_INFO_COMMAND_MIN && command <= GP1_INFO_COMMAND_MAX) ||
      command == GP1_INFO_MIRROR_50 || command == GP1_INFO_MIRROR_90 ||
      command == GP1_INFO_MIRROR_D0;
  if (is_info) {
    gp1_read_info(gpu, word);
    return;
  }
  // Only 00h-09h are GPU control commands; 09h latches the VRAM size bit.
  if (command > GP1_CMD_VRAM_SIZE) {
    return;
  }
  gp1_write_command(gpu, command, word & GPU_PARAM_MASK);
}

void gpu_init(Gpu* gpu, u16* vram) {
  CHECK(gpu);
  CHECK(vram);
  mem_zero(gpu, (iz)sizeof(*gpu));
  gpu->vram = vram;
  gpu_reset(gpu);
}

void gpu_reset(Gpu* gpu) {
  DCHECK(gpu);
  mem_zero(gpu->vram, GPU_VRAM_PIXELS * (iz)sizeof(u16));
  gpu_clear_state(gpu);
}

u32 gpu_read(Gpu* gpu, u32 offset, u32 width) {
  u32 const shift = (offset & 3u) * 8u;
  u32 const mask = width == 1 ? 0xFFu : (width == 2 ? 0xFFFFu : 0xFFFFFFFFu);

  if (offset < GPU_PORT_GP1) {
    // GP0 read port: two VRAM halfwords per 32-bit word, low first. The held
    // word is retained after a transfer ends or is aborted.
    // ps1_docs/gpu/memory-transfer-commands.md
    u32 value = gpu->info_latch;
    if (gpu->read_active) {
      value = gpu->read_fast ? read_fast_word(gpu) : read_slow_word(gpu);
      gpu->info_latch = value;
      gpu->info_valid = true;
    }
    return (value >> shift) & mask;
  }
  if (offset < GPU_PORT_WINDOW_SIZE) {
    u32 const status = gpu_status_value(gpu);
    return (status >> shift) & mask;
  }
  return 0;
}

void gpu_write(Gpu* gpu, u32 offset, u32 value, u32 width) {
  (void)width;
  if (offset == GPU_PORT_GP0) {
    gp0_write(gpu, value);
  } else if (offset == GPU_PORT_GP1) {
    gp1_write(gpu, value);
  }
}

void gpu_gp0_write(Gpu* gpu, u32 word) { gp0_write(gpu, word); }

static void upload_fast_words(Gpu* gpu, u32 const** words, iz* count) {
  u32 const* src = *words;
  iz remaining = *count;
  while (remaining > 0 && gpu->copy_fast) {
    u32 run = (u32)remaining;
    if (run > gpu->copy_fast_row_pairs) {
      run = gpu->copy_fast_row_pairs;
    }
    mem_copy(&gpu->vram[gpu->copy_fast_dst], src, (iz)run * (iz)sizeof(u32));
    gpu->gpu_stats.data_words += run;
    upload_fast_advance(gpu, run);
    src += run;
    remaining -= (iz)run;
  }
  *words = src;
  *count = remaining;
}

// Copies one contiguous run of unmasked generic-layout upload words. Returns
// false when the cursor cannot take a bulk run and must decode word by word.
static bool upload_bulk_chunk(Gpu* gpu, u32 const** words, iz* count) {
  if (!gpu->copy_active || gpu->mask_check || gpu->mask_set ||
      gpu->copy_hold_valid || gpu->copy_remaining < 2 ||
      gpu->copy_cx + 1 >= gpu->copy_w) {
    return false;
  }
  u32 const px = gpu->copy_x + gpu->copy_cx;
  u32 const py = gpu->copy_y + gpu->copy_cy;
  u32 const mx = px & (GPU_VRAM_WIDTH - 1);
  if (mx + 1 >= GPU_VRAM_WIDTH) {
    return false;
  }
  u32 run = (u32)*count;
  u32 const row_words = (gpu->copy_w - gpu->copy_cx) / 2;
  u32 const edge_words = (GPU_VRAM_WIDTH - mx) / 2;
  u32 const remaining_words = gpu->copy_remaining / 2;
  if (run > row_words) {
    run = row_words;
  }
  if (run > edge_words) {
    run = edge_words;
  }
  if (run > remaining_words) {
    run = remaining_words;
  }

  iz const index = vram_index(px, py);
  mem_copy(&gpu->vram[index], *words, (iz)run * (iz)sizeof(u32));
  if (gpu->pixel_tags != nullptr) {
    u32 const tag_pair = tag_pair32(gpu_prim_tag(gpu));
    for (u32 i = 0; i < run; i++) {
      mem_copy(&gpu->pixel_tags[index + i * 2], &tag_pair,
               (iz)sizeof(tag_pair));
    }
  }
  gpu->gpu_stats.data_words += run;
  gpu->copy_remaining -= run * 2;
  gpu->copy_cx += run * 2;
  if (gpu->copy_cx >= gpu->copy_w) {
    gpu->copy_cx -= gpu->copy_w;
    gpu->copy_cy++;
  }
  if (gpu->copy_remaining == 0) {
    gpu->copy_active = false;
  }
  *words += run;
  *count -= (iz)run;
  return true;
}

void gpu_gp0_write_words(Gpu* gpu, u32 const* words, iz count) {
  DCHECK(gpu);
  DCHECK(words || count == 0);
  while (count > 0) {
    if (gpu->copy_fast) {
      upload_fast_words(gpu, &words, &count);
      continue;
    }
    if (upload_bulk_chunk(gpu, &words, &count)) {
      continue;
    }
    gp0_write(gpu, *words++);
    count--;
  }
}

static iz read_fast_words(Gpu* gpu, u32* out, iz count) {
  iz done = 0;
  while (done < count && gpu->read_active && gpu->read_fast) {
    u32 run = (u32)(count - done);
    if (run > gpu->read_fast_row_pairs) {
      run = gpu->read_fast_row_pairs;
    }
    mem_copy(out + done, &gpu->vram[gpu->read_fast_index],
             (iz)run * (iz)sizeof(u32));
    read_fast_advance(gpu, run);
    done += (iz)run;
  }
  return done;
}

void gpu_gp0_read_words(Gpu* gpu, u32* out, iz count) {
  DCHECK(gpu);
  DCHECK(out || count == 0);
  iz i = 0;
  while (i < count && gpu->read_active) {
    if (gpu->read_fast) {
      iz const done = read_fast_words(gpu, out + i, count - i);
      if (done > 0) {
        gpu->info_latch = out[i + done - 1];
        gpu->info_valid = true;
      }
      i += done;
      continue;
    }
    out[i] = read_slow_word(gpu);
    gpu->info_latch = out[i];
    gpu->info_valid = true;
    i++;
  }
  u32 const fill = gpu->info_latch;
  for (; i < count; i++) {
    out[i] = fill;
  }
}

bool gpu_step(Gpu* gpu, u32 cpu_cycles) {
  DCHECK(gpu);

  // One CPU tick is one instruction. Keep half-cycles so the NTSC 2152.5
  // and PAL 2167.5-cycle line periods are represented without rounding.
  // ps1_docs/gpu/timings.md
  u64 const add = (u64)cpu_cycles * 2u;
  u64 const next = gpu->line_accumulator + add;
  if (next < gpu->line_half_cycles) {
    gpu->line_accumulator = next;
    return false;
  }
  gpu->line_accumulator = next;

  bool vblank_started = false;
  u32 line_half_cycles = gpu->line_half_cycles;
  while (gpu->line_accumulator >= line_half_cycles) {
    gpu->line_accumulator -= line_half_cycles;
    vblank_started =
        gpu_advance_scanline(gpu, line_half_cycles) || vblank_started;
  }
  return vblank_started;
}

static u32 gpu_cycles_to_scanlines(Gpu const* gpu, u32 crossings) {
  if (crossings == 0) {
    return 0;
  }
  u64 const half_cycles = (u64)gpu->line_half_cycles;
  if (gpu->line_accumulator >= half_cycles) {
    return 0;
  }
  u64 const total = (u64)crossings * half_cycles;
  u64 const remaining = total - gpu->line_accumulator;
  u64 const cycles = (remaining + 1u) / 2u;
  return cycles > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)cycles;
}

u32 gpu_next_scanline_cycles(Gpu const* gpu) {
  DCHECK(gpu);
  return gpu_cycles_to_scanlines(gpu, 1);
}

u32 gpu_next_field_cycles(Gpu const* gpu) {
  DCHECK(gpu);
  u32 const scanline = gpu->scanline;
  return gpu_cycles_to_scanlines(gpu, gpu->field_lines - scanline);
}

static u32 gpu_next_vblank_cycles(Gpu const* gpu) {
  DCHECK(gpu);
  u32 const scanline = gpu->scanline;
  u32 const crossings_to_wrap = gpu->field_lines - scanline;

  // VBlank is outside the active display range, so a false->true VBlank edge
  // only occurs on entering its later edge (Y2 after clamping to the field).
  // Compute the distance directly instead of scanning scanlines.
  // ps1_docs/gpu/display-control-commands-gp1.md
  u32 const y1 = gpu->display_v_start;
  u32 const y2 = gpu_vblank_end_line(gpu);
  bool has_vblank_edge = false;
  if (y1 < y2) {
    // Display [Y1, Y2): VBlank starts at Y2.
    has_vblank_edge = true;
  } else if (y1 > y2 && (y2 != 0 || y1 < gpu->field_lines)) {
    // Wrapped display [Y2, Y1): VBlank is [Y2, Y1). When Y2 is 0 the edge is
    // the field wrap itself, unless Y1 covers the whole field.
    has_vblank_edge = true;
  }

  u32 distance = crossings_to_wrap;
  if (has_vblank_edge) {
    u32 const to_edge =
        y2 >= scanline ? y2 - scanline : y2 + gpu->field_lines - scanline;
    distance = to_edge != 0 ? to_edge : gpu->field_lines;
    if (distance > crossings_to_wrap) {
      distance = crossings_to_wrap;
    }
  }
  return gpu_cycles_to_scanlines(gpu, distance);
}

u32 gpu_next_deadline_cycles(Gpu const* gpu, bool need_hblank) {
  DCHECK(gpu);
  if (need_hblank) {
    return gpu_next_scanline_cycles(gpu);
  }
  u32 const vblank = gpu_next_vblank_cycles(gpu);
  u32 const field = gpu_next_field_cycles(gpu);
  return vblank < field ? vblank : field;
}

u64 gpu_field_duration_ns(Gpu const* gpu) {
  DCHECK(gpu);
  return (u64)gpu->last_field_half_cycles * 1'000'000'000ull /
         (2ull * GPU_CPU_CLOCK_HZ);
}

GpuResult gpu_scan_peterlemon(Gpu* gpu) {
  // PeterLemon's CPUTest template draws PASS/FAIL at x=280, below the header.
  constexpr u32 RESULT_X = 280;
  constexpr u32 RESULT_WIDTH = 40;
  constexpr u32 RESULT_TOP = 16;
  bool saw_green = false;

  for (u32 y = RESULT_TOP; y < GPU_VRAM_HEIGHT; y++) {
    for (u32 x = RESULT_X; x < RESULT_X + RESULT_WIDTH; x++) {
      u16 pixel = gpu->vram[(iz)y * GPU_VRAM_WIDTH + x];
      u32 red = color15_red(pixel);
      u32 green = color15_green(pixel);
      if (red != 0 && green == 0) {
        return GpuResult::Fail;
      }
      if (green != 0 && red == 0) {
        saw_green = true;
      }
    }
  }

  if (saw_green) {
    return GpuResult::Pass;
  }
  return GpuResult::Unknown;
}

// Horizontal resolution from GP1(08). bit6 selects 368, otherwise bits 0-1
// pick 256/320/512/640. ps1_docs/gpu/display-control-commands-gp1.md
static u32 display_mode_width(Gpu const* gpu) {
  if (gpu->dm_hres2) {
    return DISPLAY_WIDTH_368;
  }
  switch ((u32)gpu->dm_hres) {
  case 0:
    return 256;
  case 1:
    return 320;
  case 2:
    return 512;
  default:
    return 640;
  }
}

GpuDisplayArea gpu_display_area(Gpu const* gpu) {
  DCHECK(gpu);

  GpuDisplayArea area{
      .x = gpu->display_start_x & (GPU_VRAM_WIDTH - 1),
      .y = gpu->display_start_y & (GPU_VRAM_HEIGHT - 1),
      .enabled = gpu->display_enabled,
      .bpp24 = gpu->dm_color24 != 0,
  };

  // width = (((X2 - X1) / clocks_per_pixel) + 2) AND NOT 3
  u32 x1 = gpu->display_h_start;
  u32 x2 = gpu->display_h_end;
  u32 cpp = gpu->dm_hres2 ? 7 : DISPLAY_CLOCKS_PER_PIXEL[(u32)gpu->dm_hres];
  u32 width = x2 > x1 ? ((((x2 - x1) / cpp) + 2) & ~3u) : 0;
  if (width == 0) {
    width = display_mode_width(gpu);
  }
  area.width = width > GPU_VRAM_WIDTH ? GPU_VRAM_WIDTH : width;

  // The vertical range has no rounding: height = Y2 - Y1. With vertical
  // interlace the two fields form one frame with twice as many lines, so the
  // scanout has to cover the full doubled rectangle.
  // ps1_docs/gpu/display-control-commands-gp1.md
  // ps1_docs/gpu/status-register.md
  u32 y1 = gpu->display_v_start & DISPLAY_COORD_MASK;
  u32 y2 = gpu->display_v_end & DISPLAY_COORD_MASK;
  u32 height = y2 > y1 ? y2 - y1 : 0;
  if (height != 0 && gpu->dm_interlace) {
    height <<= 1;
  }
  if (height == 0) {
    height = gpu->dm_vres ? DISPLAY_HEIGHT_480 : DISPLAY_HEIGHT_240;
  }
  area.height = height > GPU_VRAM_HEIGHT ? GPU_VRAM_HEIGHT : height;
  return area;
}

// Shared conversions so the single-pixel and row paths cannot diverge.
static inline u32 display_color_15(u16 color) {
  u32 red = expand5(color15_red(color));
  u32 green = expand5(color15_green(color));
  u32 blue = expand5(color15_blue(color));
  return DISPLAY_OPAQUE_ARGB | (red << 16) | (green << 8) | blue;
}

static inline u32 display_pixel_24(Gpu const* gpu, GpuDisplayArea const& area,
                                   iz row, u32 x) {
  // 24bpp stores three consecutive bytes per pixel in R/G/B order, with
  // two pixels per three halfwords. ps1_docs/gpu/video-memory-vram.md
  u32 byte = x * 3u;
  u32 half = (area.x + byte / 2u) & (GPU_VRAM_WIDTH - 1);
  u32 lane = byte & 1u;
  u16 lo = gpu->vram[row + half];
  u16 hi = gpu->vram[row + ((half + 1u) & (GPU_VRAM_WIDTH - 1))];
  u32 rgb = ((u32)lo | ((u32)hi << 16)) >> (lane * 8u);
  // Source is R in bits 0-7, G in 8-15, B in 16-23; the output is ARGB.
  return DISPLAY_OPAQUE_ARGB | ((rgb & 0xFFu) << 16) | (rgb & 0xFF00u) |
         ((rgb >> 16) & 0xFFu);
}

static inline u32 display_pixel_15(Gpu const* gpu, GpuDisplayArea const& area,
                                   iz row, u32 x) {
  // 15bpp: X wraps at the VRAM edge and bit 15 does not contribute to color.
  u32 sx = (area.x + x) & (GPU_VRAM_WIDTH - 1);
  return display_color_15(gpu->vram[row + sx]);
}

// Converts a contiguous run of 15bpp pixels that does not cross the VRAM row
// edge. SSE2 expands eight pixels at a time into two ARGB8888 stores.
static void display_15_segment(Gpu const* gpu, iz row, u32 start_x, u32 width,
                               u32* dst) {
  u16 const* src = gpu->vram + row + start_x;
  u32 i = 0;
#if defined(_M_X64) || defined(__SSE2__)
  __m128i const c1f = _mm_set1_epi16(0x1F);
  __m128i const alpha = _mm_set1_epi16((short)0xFF00u);
  for (; i + 8 <= width; i += 8) {
    __m128i v = _mm_loadu_si128((__m128i const*)(src + i));
    __m128i r = _mm_and_si128(v, c1f);
    __m128i g = _mm_and_si128(_mm_srli_epi16(v, 5), c1f);
    __m128i b = _mm_and_si128(_mm_srli_epi16(v, 10), c1f);
    r = _mm_or_si128(_mm_slli_epi16(r, 3), _mm_srli_epi16(r, 2));
    g = _mm_or_si128(_mm_slli_epi16(g, 3), _mm_srli_epi16(g, 2));
    b = _mm_or_si128(_mm_slli_epi16(b, 3), _mm_srli_epi16(b, 2));
    __m128i bg = _mm_or_si128(b, _mm_slli_epi16(g, 8));
    __m128i ra = _mm_or_si128(r, alpha);
    _mm_storeu_si128((__m128i*)(dst + i), _mm_unpacklo_epi16(bg, ra));
    _mm_storeu_si128((__m128i*)(dst + i + 4), _mm_unpackhi_epi16(bg, ra));
  }
#endif
  for (; i < width; i++) {
    dst[i] = display_color_15(src[i]);
  }
}

static void display_row_15(Gpu const* gpu, GpuDisplayArea const& area, iz row,
                           u32* dst) {
  u32 x = 0;
  u32 sx = area.x;
  while (x < area.width) {
    u32 run = area.width - x;
    if (run > GPU_VRAM_WIDTH - sx) {
      run = GPU_VRAM_WIDTH - sx;
    }
    display_15_segment(gpu, row, sx, run, dst + x);
    x += run;
    sx += run;
    if (sx >= GPU_VRAM_WIDTH) {
      sx -= GPU_VRAM_WIDTH;
    }
  }
}

// Converts two 24bpp pixels from three contiguous VRAM halfwords and returns
// the next halfword index. The pair shares its middle halfword.
static inline u32 display_24_pair(u16 const* row_vram, u32 half, u32* dst) {
  u16 lo = row_vram[half];
  u16 mid = row_vram[half + 1];
  u16 hi = row_vram[half + 2];
  dst[0] = DISPLAY_OPAQUE_ARGB | ((u32)(lo & 0xFFu) << 16) |
           ((u32)(lo & 0xFF00u)) | (u32)(mid & 0xFFu);
  dst[1] = DISPLAY_OPAQUE_ARGB | ((u32)(mid >> 8) << 16) |
           ((u32)(hi & 0xFFu) << 8) | (u32)(hi >> 8);
  return half + 3;
}

static void display_row_24(Gpu const* gpu, GpuDisplayArea const& area, iz row,
                           u32* dst) {
  u16 const* row_vram = gpu->vram + row;
  u32 x = 0;
  u32 half = area.x;
  while (x + 1 < area.width && half + 2 < GPU_VRAM_WIDTH) {
    half = display_24_pair(row_vram, half, dst + x);
    x += 2;
  }
  for (; x < area.width; x++) {
    dst[x] = display_pixel_24(gpu, area, row, x);
  }
}

static void display_row_black(u32 width, u32* dst) {
  for (u32 x = 0; x < width; x++) {
    dst[x] = DISPLAY_OPAQUE_ARGB;
  }
}

// Byte offset of a row in VRAM after the display start Y wraps at the edge.
static inline iz display_row_offset(GpuDisplayArea const& area, u32 y) {
  u32 const sy = (area.y + y) & (GPU_VRAM_HEIGHT - 1);
  return (iz)sy * GPU_VRAM_WIDTH;
}

u32 gpu_display_pixel(Gpu const* gpu, GpuDisplayArea const& area, u32 x,
                      u32 y) {
  DCHECK(gpu);

  if (!area.enabled) {
    return DISPLAY_OPAQUE_ARGB;
  }

  // Y wraps independently at the VRAM edge for both color depths.
  iz const row = display_row_offset(area, y);
  return area.bpp24 ? display_pixel_24(gpu, area, row, x)
                    : display_pixel_15(gpu, area, row, x);
}

void gpu_display_row(Gpu const* gpu, GpuDisplayArea const& area, u32 y,
                     u32* dst) {
  DCHECK(gpu);
  gpu->gpu_stats.display_pixels += area.width;

  if (!area.enabled) {
    display_row_black(area.width, dst);
    return;
  }

  iz const row = display_row_offset(area, y);
  if (area.bpp24) {
    display_row_24(gpu, area, row, dst);
  } else {
    display_row_15(gpu, area, row, dst);
  }
}
