#include "machine.h"

#include "guest_window.h"
#include "log.h"
#include "str_format.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif

// DRAM controller. ps1_docs/system/memorycontrol.md: bits 8 and 9 are the high
// bit of each /RAS bank size, bit 10 enables the second bank, and bit 11 is the
// low bit common to both. The BIOS resets to 00000B88h, which describes an 8
// MiB bank and leaves the 2 MiB of physical RAM mirrored through 8 MiB.
enum : u32 {
  MACHINE_DRAM_CTRL_OFFSET = 0x60,
  MACHINE_DRAM_CTRL_RESET = 0x00000B88,

  MACHINE_DEV2_DELAY_OFFSET = 0x10,
};

// Boot values for the memory-control block. ps1_docs/system/memorycontrol.md,
// ps1_docs/system/iomap.md. The BIOS writes these itself; seeding them makes a
// reset or a sideloaded PS-EXE see the same register state as a booted console.
struct MachineIoSeed {
  u16 offset;
  u32 value;
};

static MachineIoSeed const MACHINE_IO_SEEDS[] = {
    {0x00, 0x1F000000}, // DEV0 base
    {0x04, 0x1F802000}, // DEV8 base
    {0x08, 0x0013243F}, // DEV0 delay/size
    {0x0C, 0x00003022}, // DEV1 delay/size
    {0x10, 0x0013243F}, // DEV2 (BIOS ROM) delay/size
    {0x14, 0x200931E1}, // DEV4 (SPU) delay/size
    {0x18, 0x00020843}, // DEV5 (CD-ROM) delay/size
    {0x1C, 0x00070777}, // DEV8 delay/size
    {0x20, 0x00031125}, // COM_DELAY
    {MACHINE_DRAM_CTRL_OFFSET, MACHINE_DRAM_CTRL_RESET},
};

// Locked I/O ranges. ps1_docs/system/unpredictablethings.md: accessing these
// gaps generates an exception. 1F8010F8h..FFh stays ignored rather than faulted
// because iomap.md lists it as unknown.
struct MachineIoLockedRange {
  u16 start;
  u16 end;
};

static MachineIoLockedRange const MACHINE_IO_LOCKED[] = {
    {0x024, 0x040}, {0x064, 0x070}, {0x078, 0x080}, {0x140, 0x800},
    {0x804, 0x810}, {0x818, 0x820}, {0x828, 0xC00},
};

static bool machine_io_locked(u32 offset) {
  for (iz i = 0; i < countof(MACHINE_IO_LOCKED); i++) {
    if (offset >= MACHINE_IO_LOCKED[i].start &&
        offset < MACHINE_IO_LOCKED[i].end) {
      return true;
    }
  }
  return false;
}

static u32 machine_io_word(Machine const* machine, u32 offset) {
  u8 const* bytes = &machine->io_regs[offset];
  return (u32)bytes[0] | ((u32)bytes[1] << 8) | ((u32)bytes[2] << 16) |
         ((u32)bytes[3] << 24);
}

static void machine_apply_dram_ctrl(Machine* machine) {
  u32 value = machine_io_word(machine, MACHINE_DRAM_CTRL_OFFSET);
  u32 bank_step0 = (((value >> 9) & 1u) << 1) | ((value >> 11) & 1u);
  u32 bank_step1 = (((value >> 8) & 1u) << 1) | ((value >> 11) & 1u);
  u32 window = BUS_RAM_MIRROR_MIN << bank_step0;
  if ((value & (1u << 10)) != 0) {
    window += BUS_RAM_MIRROR_MIN << bank_step1;
  }
  bus_set_ram_mirror_size(&machine->bus, window);
}

// DEV2's size field selects the BIOS window. ps1_docs/system/memorymap.md: the
// 512 KiB image is mirrored through the last 4 MiB when the window is large
// enough; the default value describes the 512 KiB region only.
static void machine_apply_dev2_window(Machine* machine) {
  u32 value = machine_io_word(machine, MACHINE_DEV2_DELAY_OFFSET);
  u32 address_bits = (value >> 16) & 0x1Fu;
  bus_set_bios_mirror(&machine->bus, address_bits >= 22);
}

// Device accesses are cold enough that the trace pointer test can sit in front
// of every read and write. `trace_dev` is null on normal runs. The executing
// address is `current_pc`; `cpu.pc` already points at the next fetch.
static void machine_trace_access(Machine* machine, char const* region,
                                 u32 offset, bool write, u32 value) {
  if (machine->debug_trace) {
    machine->debug_trace(machine->debug_trace_ctx, region, offset, write,
                         value);
  }
  TraceDev* trace = machine->trace_dev;
  if (!trace) {
    return;
  }
  trace_dev_access(trace, machine->gpu.field_index, machine->cpu.cycles_total,
                   machine->cpu.current_pc, region, offset, write, value);
}

static void machine_seed_io_regs(Machine* machine) {
  for (iz i = 0; i < countof(MACHINE_IO_SEEDS); i++) {
    u32 offset = MACHINE_IO_SEEDS[i].offset;
    u32 value = MACHINE_IO_SEEDS[i].value;
    for (u32 byte = 0; byte < 4; byte++) {
      machine->io_regs[offset + byte] = (u8)(value >> (byte * 8));
    }
  }
  machine_apply_dram_ctrl(machine);
  machine_apply_dev2_window(machine);
}

// Scheduled-run helpers. Each materializes the addressed device to the
// current CPU cycle; they are no-ops while the precise path is stepping.
static void machine_sync_gpu_timers(Machine* machine);
static void machine_sync_sio0(Machine* machine);
static void machine_sync_cdrom(Machine* machine);
static void machine_sync_dma(Machine* machine);
static void machine_sync_mdec(Machine* machine);
static void machine_sync_spu(Machine* machine);
static void sync_spu_irq(Machine* machine);
static void sync_sio_irqs(Machine* machine);
static bool machine_watch_append(Machine* machine, u32 pc);

static inline void machine_mark_deadlines(Machine* machine, u32 devices) {
  machine->deadline_dirty |= devices;
}

static inline void machine_mark_irq(Machine* machine, u32 sources) {
  machine->irq_dirty |= sources;
}

static u32 machine_io_read(void* ctx, u32 offset, u32 width) {
  Machine* machine = (Machine*)ctx;
  u32 p = offset & 0xFFFu;
  if (p >= CDROM_IO_OFFSET && p < CDROM_IO_OFFSET + CDROM_SIZE) {
    u32 value = 0;
    if (machine->cdrom.disc.present) {
      machine_sync_cdrom(machine);
      value = cdrom_read(&machine->cdrom, p - CDROM_IO_OFFSET, width);
      machine_mark_deadlines(machine, MACHINE_DEVICE_CDROM | MACHINE_DEVICE_SPU);
      machine_mark_irq(machine, MACHINE_IRQ_CDROM);
    }
    machine_trace_access(machine, "cd", p - CDROM_IO_OFFSET, false, value);
    return value;
  }
  if (p >= SIO0_IO_OFFSET && p < SIO0_IO_OFFSET + SIO0_SIZE) {
    machine_sync_sio0(machine);
    u32 value = sio0_read(&machine->sio0, p - SIO0_IO_OFFSET, width);
    machine_mark_deadlines(machine, MACHINE_DEVICE_SIO0);
    machine_mark_irq(machine, MACHINE_IRQ_SIO0);
    machine_trace_access(machine, "sio", p - SIO0_IO_OFFSET, false, value);
    return value;
  }
  if (p >= SIO1_IO_OFFSET && p < SIO1_IO_OFFSET + SIO1_SIZE) {
    u32 value = sio1_read(&machine->sio1, p - SIO1_IO_OFFSET, width);
    machine_trace_access(machine, "sio1", p - SIO1_IO_OFFSET, false, value);
    return value;
  }
  if (p >= 0x100 && p < 0x100 + TIMERS_SIZE) {
    machine_sync_gpu_timers(machine);
    u32 value = timers_read(&machine->timers, p - 0x100, width);
    machine_mark_deadlines(machine, MACHINE_DEVICE_TIMERS | MACHINE_DEVICE_GPU);
    machine_trace_access(machine, "timer", p - 0x100, false, value);
    return value;
  }
  if (machine_io_locked(p)) {
    // ps1_docs/system/unpredictablethings.md: the gaps inside the I/O block
    // raise an exception instead of responding.
    machine->bus.fault = true;
    return 0;
  }

  u32 value = 0;
  for (u32 i = 0; i < width && p + i < (u32)sizeof(machine->io_regs); i++) {
    u8 byte = machine->io_regs[p + i];
    // Delay/Size bit 30 always reads zero. ps1_docs/system/memorycontrol.md
    if (p + i >= 0x08 && p + i < 0x20 && ((p + i) & 3u) == 3u) {
      byte &= 0xBFu;
    }
    value |= (u32)byte << (i * 8);
  }
  machine_trace_access(machine, "io", p, false, value);
  return value;
}

static void machine_io_write(void* ctx, u32 offset, u32 value, u32 width) {
  Machine* machine = (Machine*)ctx;
  u32 p = offset & 0xFFFu;
  if (p >= CDROM_IO_OFFSET && p < CDROM_IO_OFFSET + CDROM_SIZE) {
    machine_trace_access(machine, "cd", p - CDROM_IO_OFFSET, true, value);
    if (machine->cdrom.disc.present) {
      machine_sync_cdrom(machine);
      cdrom_write(&machine->cdrom, p - CDROM_IO_OFFSET, value, width);
      machine_mark_deadlines(machine, MACHINE_DEVICE_CDROM | MACHINE_DEVICE_SPU);
      machine_mark_irq(machine, MACHINE_IRQ_CDROM);
    }
    return;
  }
  if (p >= SIO0_IO_OFFSET && p < SIO0_IO_OFFSET + SIO0_SIZE) {
    machine_sync_sio0(machine);
    machine_trace_access(machine, "sio", p - SIO0_IO_OFFSET, true, value);
    sio0_write(&machine->sio0, p - SIO0_IO_OFFSET, value, width);
    machine_mark_deadlines(machine, MACHINE_DEVICE_SIO0);
    machine_mark_irq(machine, MACHINE_IRQ_SIO0);
    return;
  }
  if (p >= SIO1_IO_OFFSET && p < SIO1_IO_OFFSET + SIO1_SIZE) {
    machine_trace_access(machine, "sio1", p - SIO1_IO_OFFSET, true, value);
    sio1_write(&machine->sio1, p - SIO1_IO_OFFSET, value, width);
    machine_mark_irq(machine, MACHINE_IRQ_SIO1);
    return;
  }
  if (p >= 0x100 && p < 0x100 + TIMERS_SIZE) {
    machine_sync_gpu_timers(machine);
    machine_trace_access(machine, "timer", p - 0x100, true, value);
    timers_write(&machine->timers, p - 0x100, value, width);
    machine_mark_deadlines(machine, MACHINE_DEVICE_TIMERS | MACHINE_DEVICE_GPU);
    return;
  }
  // COM_DELAY selects the slower BIOS ROM access timing once the CD-ROM
  // code programs it. ps1_docs/cpu/cpuspecifications.md
  if ((p & ~3u) == 0x20) {
    bus_set_bios_cycles(&machine->bus, (value >> 16) == 0 ? 33 : 27);
  }
  if (machine_io_locked(p)) {
    machine->bus.fault = true;
    return;
  }
  // On-die registers latch the full bus word at the addressed word, with the
  // source shifted into the addressed byte lane.
  // ps1_docs/system/partialwordwrites.md
  u32 base = p & ~3u;
  for (u32 i = 0; i < 4 && base + i < (u32)sizeof(machine->io_regs); i++) {
    machine->io_regs[base + i] = (u8)(value >> (i * 8));
  }
  machine_trace_access(machine, "io", p, true, value);
  if (base == MACHINE_DRAM_CTRL_OFFSET) {
    machine_apply_dram_ctrl(machine);
  }
  if (base == MACHINE_DEV2_DELAY_OFFSET) {
    machine_apply_dev2_window(machine);
  }
}

// Undriven expansion bus: every byte lane reads one. A 32-bit access therefore
// returns FFFFFFFFh, not 000000FFh. ps1_docs/pio/expansionportpio.md
static u32 machine_dummy_read(void*, u32, u32 width) {
  if (width >= 4) {
    return 0xFFFFFFFFu;
  }
  return width == 2 ? 0xFFFFu : 0xFFu;
}

static void machine_dummy_write(void*, u32, u32, u32) {}

static void sync_gpu_irq(Machine* machine);

static u32 machine_gpu_read(void* ctx, u32 offset, u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_sync_gpu_timers(machine);
  u32 value = gpu_read(&machine->gpu, offset, width);
  machine_mark_deadlines(machine, MACHINE_DEVICE_GPU | MACHINE_DEVICE_TIMERS);
  machine_trace_access(machine, "gpu", offset, false, value);
  return value;
}

static void machine_gpu_write(void* ctx, u32 offset, u32 value, u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_sync_gpu_timers(machine);
  machine_trace_access(machine, "gpu", offset, true, value);
  // On-die stores latch the full word: the source is already shifted into the
  // addressed byte lane, so decode against the aligned GP0/GP1 register.
  u32 const status_before = machine->interrupts.status;
  gpu_write(&machine->gpu, offset & ~3u, value, width);
  machine_mark_deadlines(machine, MACHINE_DEVICE_GPU | MACHINE_DEVICE_TIMERS);
  machine_mark_irq(machine, MACHINE_IRQ_GPU);
  // GPU writes normally complete the block without a scheduler round trip, so
  // latching GP0(1Fh) must update I_STAT and the CPU interrupt line here.
  sync_gpu_irq(machine);
  u32 const line_before = machine->interrupts.cpu_line;
  interrupts_update_cpu(&machine->interrupts, &machine->cpu);
  if (machine->interrupts.cpu_line != line_before) {
    cpu_refresh_irq_pending(&machine->cpu);
  }
  // A new IRQ status edge keeps the scheduler boundary timing; trace hooks and
  // debug tracers retain the old stop-after-write behavior.
  if (machine->interrupts.status != status_before ||
      machine->debug_trace != nullptr || machine->trace_dev != nullptr) {
    machine->bus.immediate = true;
  }
}

static u32 machine_interrupts_read(void* ctx, u32 offset, u32 width) {
  Machine* machine = (Machine*)ctx;
  u32 value = interrupts_read(&machine->interrupts, offset, width);
  machine_trace_access(machine, "irq", offset, false, value);
  return value;
}

static void machine_interrupts_write(void* ctx, u32 offset, u32 value,
                                     u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_trace_access(machine, "irq", offset, true, value);
  bool acknowledges_cdrom =
      offset == 0 && (value & (1u << INTERRUPTS_IRQ_CDROM)) == 0;
  bool acknowledges_spu =
      offset == 0 && (value & (1u << INTERRUPTS_IRQ_SPU)) == 0;
  bool acknowledges_controller =
      offset == 0 && (value & (1u << INTERRUPTS_IRQ_CONTROLLER)) == 0;
  bool acknowledges_sio =
      offset == 0 && (value & (1u << INTERRUPTS_IRQ_SIO)) == 0;
  interrupts_write(&machine->interrupts, offset, value, width);

  // IRQ2 is a level from HINTSTS. The kernel acknowledges I_STAT before it
  // clears the cause through HCLRCTL, so re-latch while the line is high.
  if (acknowledges_cdrom && cdrom_irq_level(&machine->cdrom)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_CDROM);
  }
  // IRQ9 is a level from STATX bit 6 while ATTR bit 6 enables it.
  if (acknowledges_spu && spu_irq_level(&machine->spu)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_SPU);
  }
  // Controller (IRQ7) and SIO1 (IRQ8) requests stay asserted until software
  // clears them through their own control registers.
  if (acknowledges_controller && machine->sio0.irq) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_CONTROLLER);
  }
  if (acknowledges_sio && machine->sio1.irq) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_SIO);
  }
}

static u32 machine_spu_read(void* ctx, u32 offset, u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_sync_spu(machine);
  u32 value = spu_read(&machine->spu, offset, width);
  machine_mark_deadlines(machine, MACHINE_DEVICE_SPU);
  machine_mark_irq(machine, MACHINE_IRQ_SPU);
  machine_trace_access(machine, "spu", offset, false, value);
  return value;
}

static void machine_spu_write(void* ctx, u32 offset, u32 value, u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_sync_spu(machine);
  machine_trace_access(machine, "spu", offset, true, value);
  spu_write(&machine->spu, offset, value, width);
  machine_mark_deadlines(machine, MACHINE_DEVICE_SPU);
  machine_mark_irq(machine, MACHINE_IRQ_SPU);
}

static void machine_cd_audio(void* ctx, s16* left, s16* right) {
  Machine* machine = (Machine*)ctx;
  bool const was_active = machine->cdrom.playing || machine->cdrom.xa_active;
  cdrom_cdda_frame(&machine->cdrom, left, right);
  // CD-DA/XA consumption advances playback position and can queue play
  // reports or end-of-playback causes, which may arm CD-ROM deadlines.
  if (was_active) {
    machine->deadline_dirty |= MACHINE_DEVICE_CDROM;
    machine->irq_dirty |= MACHINE_IRQ_CDROM;
  }
}

static void machine_cd_audio_block(void* ctx, s16* interleaved, u32 frames) {
  Machine* machine = (Machine*)ctx;
  bool const was_active = machine->cdrom.playing || machine->cdrom.xa_active;
  cdrom_cdda_render(&machine->cdrom, interleaved, frames);
  if (was_active) {
    machine->deadline_dirty |= MACHINE_DEVICE_CDROM;
    machine->irq_dirty |= MACHINE_IRQ_CDROM;
  }
}

static bool machine_cd_audio_active(void* ctx) {
  Machine const* machine = (Machine const*)ctx;
  return machine->cdrom.playing || machine->cdrom.xa_active;
}

static u32 machine_mdec_read(void* ctx, u32 offset, u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_sync_mdec(machine);
  u32 value = mdec_read(&machine->mdec, offset & ~3u);
  u32 shift = (offset & 3u) * 8u;
  u32 result = value;
  if (width < 4) {
    u32 mask = (1u << (width * 8u)) - 1u;
    result = (value >> shift) & mask;
  }
  machine_mark_deadlines(machine, MACHINE_DEVICE_MDEC);
  machine_trace_access(machine, "mdec", offset, false, result);
  return result;
}

static void machine_mdec_write(void* ctx, u32 offset, u32 value, u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_sync_mdec(machine);
  machine_trace_access(machine, "mdec", offset, true, value);
  if (width == 4) {
    mdec_write(&machine->mdec, offset, value);
    machine_mark_deadlines(machine, MACHINE_DEVICE_MDEC);
  }
}

static u32 machine_dma_read(void* ctx, u32 offset, u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_sync_dma(machine);
  u32 value = dma_read(&machine->dma, offset, width);
  machine_mark_deadlines(machine, MACHINE_DEVICE_DMA);
  machine_trace_access(machine, "dma", offset, false, value);
  return value;
}

static void machine_dma_write(void* ctx, u32 offset, u32 value, u32 width) {
  Machine* machine = (Machine*)ctx;
  machine_sync_dma(machine);
  machine_trace_access(machine, "dma", offset, true, value);
  if (dma_write(&machine->dma, offset, value, width)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_DMA);
  }
  machine_mark_deadlines(machine, MACHINE_DEVICE_DMA);
}

#if SLOP_ENABLE_FASTMEM
namespace {
// The window is indexed by guest virtual address (4 GiB). RAM and BIOS mirrors
// are mapped at their KUSEG/KSEG0/KSEG1 aliases; everything else stays unmapped
// so direct accesses fault into the checked path. The valid 1 KiB scratchpad
// ranges are served by a JIT fault stub against Bus::scratch because their
// 4 KiB host page also contains the I/O block and invalid tail.
// ps1_docs/system/memorymap.md
constexpr iz GUEST_WINDOW_RESERVE = (iz)4 << 30;
constexpr iz GUEST_BACKING_BIOS = BUS_RAM_SIZE;
constexpr iz GUEST_BACKING_SIZE = BUS_RAM_SIZE + BUS_BIOS_SIZE;

constexpr u32 GUEST_RAM_ALIASES[] = {0x00000000u, 0x80000000u, 0xA0000000u};
constexpr u32 GUEST_BIOS_ALIASES[] = {BUS_BIOS_BASE, 0x9FC00000u, 0xBFC00000u};
constexpr u32 GUEST_RAM_VIEW_SIZE = BUS_RAM_MIRROR_MIN;
constexpr u32 GUEST_BIOS_VIEW_SIZE = BUS_BIOS_SIZE;
constexpr u32 GUEST_BIOS_MIRROR_SIZE = BUS_BIOS_MIRROR_END - BUS_BIOS_BASE;

static bool machine_map_guest_window(GuestWindow* window) {
  // Map the maximum mirror spans once. DRAM_CTRL and DEV2 changes only
  // toggle protection in `bus_rebuild_pages`, so a stale span faults rather
  // than exposing bytes that are no longer mapped by the bus LUT.
  for (u32 base : GUEST_RAM_ALIASES) {
    for (u32 offset = 0; offset < BUS_RAM_MIRROR_MAX;
         offset += GUEST_RAM_VIEW_SIZE) {
      if (!guest_window_map(window, offset & (BUS_RAM_SIZE - 1), base + offset,
                            GUEST_RAM_VIEW_SIZE, true)) {
        return false;
      }
    }
  }
  for (u32 base : GUEST_BIOS_ALIASES) {
    for (u32 offset = 0; offset < GUEST_BIOS_MIRROR_SIZE;
         offset += GUEST_BIOS_VIEW_SIZE) {
      // Writable until machine_create copies the configured image in;
      // bus_init then protects every BIOS view read-only.
      if (!guest_window_map(window, GUEST_BACKING_BIOS, base + offset,
                            GUEST_BIOS_VIEW_SIZE, true)) {
        return false;
      }
    }
  }
  return true;
}
} // namespace
#endif

static void machine_destroy_cb(void* ctx) { machine_destroy((Machine*)ctx); }

void machine_destroy(Machine* machine) {
  if (!machine) {
    return;
  }
  // The JIT registry lives in a process-wide allocator, not this arena;
  // release its spans now so they do not accumulate across machines.
  if (machine->cache.jit != nullptr && machine->cache.jit->flush != nullptr) {
    machine->cache.jit->flush(machine->cache.jit->ctx);
  }
  if (machine->bus.window) {
    bus_low_ram_forget(&machine->bus);
    guest_window_destroy(machine->bus.window);
    machine->bus.window = nullptr;
    machine->bus.fastmem_base = nullptr;
  }
}

Machine* machine_create(Arena* persistent, MachineConfig const& config) {
  CHECK(persistent);

  Machine* machine = push_struct(persistent, Machine);
  machine->persistent = persistent;
  machine->region = config.region;

  GuestWindow* window = nullptr;
#if SLOP_ENABLE_FASTMEM
  if (config.fastmem) {
    window = guest_window_create(persistent, GUEST_WINDOW_RESERVE,
                                 GUEST_BACKING_SIZE);
    if (window != nullptr && !machine_map_guest_window(window)) {
      guest_window_destroy(window);
      window = nullptr;
    }
  }
#endif

  u8* ram = nullptr;
  u8* bios_ram = nullptr;
  u8* scratch = push_array(persistent, u8, BUS_SCRATCH_SIZE);
  if (window != nullptr) {
    ram = window->base;
    bios_ram = window->base + BUS_BIOS_BASE;
  } else {
    ram = push_array(persistent, u8, BUS_RAM_SIZE);
    bios_ram = push_array(persistent, u8, BUS_BIOS_SIZE);
  }

  // VRAM and SPU RAM are zeroed by gpu_init/spu_init's reset below.
  u16* vram = push_array_no_zero(persistent, u16, GPU_VRAM_PIXELS);
  u32 card_count = 0;
  for (u32 i = 0; i < 2; i++) {
    if (config.card_present[i]) {
      card_count++;
    }
  }
  // Each present card is fully initialized by the load or format below, so
  // only present cards need storage and do not need zeroing here.
  u8* card_data = nullptr;
  if (card_count != 0) {
    card_data = push_array_no_zero(persistent, u8,
                                   (iz)card_count * MEMORY_CARD_SIZE);
  }
  u8* spu_ram = push_array_no_zero(persistent, u8, SPU_RAM_SIZE);
  u32* mdec_input = push_array(persistent, u32, MDEC_INPUT_WORDS);
  u8* mdec_output = push_array(persistent, u8, MDEC_OUTPUT_BYTES);

  if (config.bios && config.bios_len > 0) {
    iz copy_len = config.bios_len < (iz)BUS_BIOS_SIZE ? config.bios_len
                                                      : (iz)BUS_BIOS_SIZE;
    mem_copy(bios_ram, config.bios, copy_len);
  }

  bus_init(&machine->bus, persistent, ram, bios_ram, scratch, window);
  code_cache_init(&machine->cache, persistent);
  machine->bus.cache = &machine->cache;
  gpu_init(&machine->gpu, vram);
  CHECK(bus_register(&machine->bus, 0x1F801810, 0x8, machine_gpu_read,
                     machine_gpu_write, machine, RegionKind::OnDie, false));
  CHECK(bus_register(&machine->bus, INTERRUPTS_BASE, INTERRUPTS_SIZE,
                     machine_interrupts_read, machine_interrupts_write, machine,
                     RegionKind::OnDie));
  CHECK(bus_register(&machine->bus, DMA_BASE, DMA_SIZE, machine_dma_read,
                     machine_dma_write, machine, RegionKind::OnDie));
  // Registered before the shared 0x1F801000 block so its 16-bit bus rules win
  // over that block's 32-bit lane dispatch. ps1_docs/spu/…
  CHECK(bus_register(&machine->bus, SPU_BASE, SPU_SIZE, machine_spu_read,
                     machine_spu_write, machine, RegionKind::Sbus16));
  CHECK(bus_register(&machine->bus, MDEC_BASE, MDEC_SIZE, machine_mdec_read,
                     machine_mdec_write, machine, RegionKind::OnDie));
  CHECK(bus_register(&machine->bus, 0x1F801000, 0x1000, machine_io_read,
                     machine_io_write, machine, RegionKind::OnDie));
  CHECK(bus_register(&machine->bus, 0x1F802000, 0x2000, machine_dummy_read,
                     machine_dummy_write, nullptr, RegionKind::OnDie));
  CHECK(bus_register(&machine->bus, 0x1F000000, 0x800000, machine_dummy_read,
                     machine_dummy_write, nullptr, RegionKind::OnDie));
  CHECK(bus_register(&machine->bus, 0x1FA00000, 0x200000, machine_dummy_read,
                     machine_dummy_write, nullptr, RegionKind::OnDie));
  interrupts_reset(&machine->interrupts);
  dma_reset(&machine->dma);
  timers_reset(&machine->timers);
  machine->timer_irq_levels = 0;
  sio0_reset(&machine->sio0);
  sio1_reset(&machine->sio1);
  machine->sio0.pad_input = config.pad_input;
  machine->sio0.pad_input_ctx = config.pad_input_ctx;
  machine->sio0.pad_output = config.pad_output;
  machine->sio0.pad_output_ctx = config.pad_output_ctx;
  u32 card_slot = 0;
  for (u32 i = 0; i < 2; i++) {
    Sio0Port* port = &machine->sio0.port[i];
    machine->card_path[i] = config.card_path[i];
    port->pad.present = config.pad_present[i];
    port->pad.state.buttons = PAD_BUTTONS_RELEASED;
    if (config.card_present[i]) {
      port->card.data = card_data + (iz)(card_slot++) * MEMORY_CARD_SIZE;
      port->card.flag = 0x08;
      bool loaded = false;
      if (config.card_path[i].len > 0) {
        iz mark = arena_pos(persistent);
        Str contents{};
        if (file_read(persistent, config.card_path[i], &contents) &&
            contents.len >= (iz)MEMORY_CARD_SIZE) {
          mem_copy(port->card.data, contents.data, MEMORY_CARD_SIZE);
          loaded = true;
        }
        arena_pop_to(persistent, mark);
      }
      if (!loaded) {
        memory_card_format(port->card.data);
      }
    } else {
      port->card.data = nullptr;
    }
  }
  cdrom_init(&machine->cdrom, config.disc, config.region);
  machine->cdrom.trace = config.trace_cd;
  if (config.trace_cd) {
    // The trace bool gates the call sites; this makes the log show them.
    slop::log::set_level(slop::log::Channel::Cdrom, slop::log::Level::Debug);
  }
  spu_init(&machine->spu, spu_ram, config.audio_sink);
  if (config.disc && config.disc->present) {
    machine->spu.cd_source.frame = machine_cd_audio;
    machine->spu.cd_source.frame_block = machine_cd_audio_block;
    machine->spu.cd_source.active = machine_cd_audio_active;
    machine->spu.cd_source.ctx = machine;
  }
  machine->spu_clock = SpuClock::Cycle;
  mdec_init(&machine->mdec, mdec_input, mdec_output);
  machine_seed_io_regs(machine);
  cpu_reset(&machine->cpu);
  machine->deadline_dirty = MACHINE_DEVICE_ALL;
  machine->irq_dirty = MACHINE_IRQ_ALL;
  CHECK(machine_watch_append(machine, MACHINE_SIDELOAD_HOOK));
  // The TTY poller matches physical offsets A0h/B0h, so every fetch alias of
  // those offsets is observed, not just the KSEG1 BIOS address.
  CHECK(machine_watch_append(machine, 0x000000A0u));
  CHECK(machine_watch_append(machine, 0x800000A0u));
  CHECK(machine_watch_append(machine, 0xA00000A0u));
  CHECK(machine_watch_append(machine, 0xBFC000A0u));
  CHECK(machine_watch_append(machine, 0x9FC000A0u));
  CHECK(machine_watch_append(machine, 0x000000B0u));
  CHECK(machine_watch_append(machine, 0x800000B0u));
  CHECK(machine_watch_append(machine, 0xA00000B0u));
  CHECK(machine_watch_append(machine, 0xBFC000B0u));
  CHECK(machine_watch_append(machine, 0x9FC000B0u));
  CHECK(cpu_watch_hash_build(machine->watch_pc, machine->watch_count,
                             machine->watch_hash));
  interrupts_update_cpu(&machine->interrupts, &machine->cpu);
  arena_on_destroy(persistent, machine_destroy_cb, machine);
  return machine;
}

void machine_save_cards(Machine* machine) {
  CHECK(machine);
  for (u32 i = 0; i < 2; i++) {
    Str path = machine->card_path[i];
    u8* data = machine->sio0.port[i].card.data;
    if (path.len <= 0 || !data) {
      continue;
    }
    if (!file_write(path, data, MEMORY_CARD_SIZE)) {
      LOG_ERROR(Card, "could not write memory card image: {}", path);
    }
  }
}

static bool machine_watch_append(Machine* machine, u32 pc) {
  CHECK(machine);
  for (iz i = 0; i < machine->watch_count; i++) {
    if (machine->watch_pc[i] == pc) {
      return true;
    }
  }
  if (machine->watch_count >= (iz)countof(machine->watch_pc)) {
    return false;
  }
  machine->watch_pc[machine->watch_count++] = pc;
  return true;
}

bool machine_add_watch_pc(Machine* machine, u32 pc) {
  CHECK(machine);
  iz const before = machine->watch_count;
  if (!machine_watch_append(machine, pc)) {
    return false;
  }
  if (machine->watch_count == before) {
    return true;
  }
  CHECK(cpu_watch_hash_build(machine->watch_pc, machine->watch_count,
                             machine->watch_hash));
  return true;
}

bool machine_watch_contains(Machine const* machine, u32 pc) {
  CHECK(machine);
  for (iz i = 0; i < machine->watch_count; i++) {
    if (machine->watch_pc[i] == pc) {
      return true;
    }
  }
  return false;
}

void machine_ack_watch(Machine* machine) {
  CHECK(machine);
  machine->watch_ack = true;
}

void machine_reset(Machine* machine) {
  CHECK(machine);
  bus_reset(&machine->bus);
  interrupts_reset(&machine->interrupts);
  dma_reset(&machine->dma);
  timers_reset(&machine->timers);
  machine->timer_irq_levels = 0;
  machine->device_cycles = 0;
  machine->device_hblank_ticks = 0;
  machine->device_vblank_ticks = 0;
  sio0_reset(&machine->sio0);
  sio1_reset(&machine->sio1);
  cdrom_reset(&machine->cdrom);
  cpu_reset(&machine->cpu);
  gpu_reset(&machine->gpu);
  spu_reset(&machine->spu);
  mdec_reset(&machine->mdec);
  machine->gpu_last_cycle = 0;
  machine->timers_last_cycle = 0;
  machine->sio0_last_cycle = 0;
  machine->cdrom_last_cycle = 0;
  machine->dma_last_cycle = 0;
  machine->spu_last_cycle = 0;
  machine->mdec_last_cycle = 0;
  machine->trace_last_cycle = 0;
  machine->scheduler_started = false;
  machine->deadline_dirty = MACHINE_DEVICE_ALL;
  machine->irq_dirty = MACHINE_IRQ_ALL;
  machine->watch_ack = false;
  machine->bus.immediate = false;
  mem_zero(machine->bus.ram, BUS_RAM_SIZE);
  mem_zero(machine->bus.scratch, BUS_SCRATCH_SIZE);
  mem_zero(machine->io_regs, (iz)sizeof(machine->io_regs));
  machine_seed_io_regs(machine);
  interrupts_update_cpu(&machine->interrupts, &machine->cpu);
}

void machine_set_spu_clock(Machine* machine, SpuClock clock) {
  CHECK(machine);
  machine->spu_clock = clock;
  machine->spu.cycle_accum = 0;
  machine->spu_last_cycle = machine->cpu.cycles_total;
  machine_mark_deadlines(machine, MACHINE_DEVICE_SPU);
}

void machine_audio_advance(Machine* machine, u32 frames) {
  CHECK(machine);
  DCHECK(machine->spu_clock == SpuClock::Host);
  if (frames == 0) {
    return;
  }
  spu_step(&machine->spu, frames * SPU_SAMPLE_CYCLES);
  machine->spu_last_cycle = machine->cpu.cycles_total;
  machine_mark_deadlines(machine, MACHINE_DEVICE_SPU);
  // Host-clock sample ticks can latch the SPU IRQ address reach (or clear a
  // level through a scripted key-off). Publish the new line immediately so
  // the guest can service it before the next CPU chunk runs.
  machine_mark_irq(machine, MACHINE_IRQ_SPU);
  sync_spu_irq(machine);
  interrupts_update_cpu(&machine->interrupts, &machine->cpu);
}

void machine_audio_flush(Machine* machine) {
  CHECK(machine);
  spu_flush(&machine->spu);
}

void machine_audio_sync(Machine* machine, u32 frames) {
  CHECK(machine);
  DCHECK(machine->spu_clock == SpuClock::Host);
  machine_audio_advance(machine, frames);
  machine_audio_flush(machine);
}

// Timer sources are level lines; raise the CPU interrupt on a 0->1 transition.
static void raise_timer_interrupts(Machine* machine, u32 cycles,
                                   u32 hblank_ticks, u32 vblank_ticks) {
  u32 timer_levels =
      timers_step(&machine->timers, cycles, hblank_ticks, vblank_ticks);
  u32 timer_rising = timer_levels & ~machine->timer_irq_levels;
  machine->timer_irq_levels = timer_levels;

  if (timer_rising & (1u << 0)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_TIMER0);
  }
  if (timer_rising & (1u << 1)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_TIMER1);
  }
  if (timer_rising & (1u << 2)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_TIMER2);
  }
}

// GP0(1Fh) is a latched request line: raise on assertion. I_STAT stays set
// until software acknowledges it, even when the GPU flag is reset by GP1(02h).
// ps1_docs/system/interrupts.md
static void sync_gpu_irq(Machine* machine) {
  if (machine->gpu.irq_request && !machine->gpu.irq_line) {
    machine->gpu.irq_line = true;
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_GPU);
  } else if (!machine->gpu.irq_request) {
    machine->gpu.irq_line = false;
  }
}

// CD-ROM interrupt source 2 is a level: (HINTSTS & HINTMSK) != 0. The I_STAT
// bit latches on the rising edge and is cleared only by software; the
// acknowledge re-latch below recovers from an acknowledge ordered before
// HCLRCTL. ps1_docs/system/interrupts.md
static void sync_cdrom_irq(Machine* machine) {
  Cdrom const* cdrom = &machine->cdrom;
  bool level = (cdrom->cause & cdrom->hintmsk) != 0;
  if (level && !machine->cdrom.irq_line) {
    machine->cdrom.irq_line = true;
    if (machine->cdrom.trace) {
      LOG_DEBUG(Cdrom, "irq2 raise (hintsts {:02x} mask {:02x})",
                machine->cdrom.cause, machine->cdrom.hintmsk);
    }
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_CDROM);
  } else if (!level) {
    machine->cdrom.irq_line = false;
  }
}

// SPU interrupt source 9 is a level: STATX bit 6 latched while ATTR bit 6
// enables it. ps1_docs/spu/soundprocessingunitspu.md, SPUSTAT.
static void sync_spu_irq(Machine* machine) {
  Spu const* spu = &machine->spu;
  bool level = spu->irq && spu->control_irq_enable != 0;
  if (level && !machine->spu.irq_line) {
    machine->spu.irq_line = true;
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_SPU);
  } else if (!level) {
    machine->spu.irq_line = false;
  }
}

// SIO0 (source 7) and SIO1 (source 8) requests stay asserted until software
// clears them through their own control registers.
static void sync_sio_irqs(Machine* machine) {
  if (machine->sio0.irq) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_CONTROLLER);
  }
  if (machine->sio1.irq) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_SIO);
  }
}

static void machine_advance_gpu(Machine* machine, u32 cycles, u32* hblank_ticks,
                                u32* vblank_ticks) {
  u32 const hblank_before = machine->gpu.hblank_count;
  u32 const vblank_before = machine->gpu.vblank_count;
  if (gpu_step(&machine->gpu, cycles)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_VBLANK);
    // Deliver all silent audio owed to the completed field before the flush.
    if (machine->spu_clock == SpuClock::Cycle) {
      machine_sync_spu(machine);
    }
    spu_flush(&machine->spu);
  }
  if (hblank_ticks) {
    *hblank_ticks = machine->gpu.hblank_count - hblank_before;
  }
  if (vblank_ticks) {
    *vblank_ticks = machine->gpu.vblank_count - vblank_before;
  }
}

// GPU and timers advance together so hblank/VBlank events and timer gating
// stay aligned. When a timer consumes GPU edges, split the timer advance at
// the crossing cycle instead of feeding the whole interval to the gating
// check (the precise path sees the edge on one instruction only).
static void machine_sync_gpu_timers(Machine* machine) {
  if (!machine->scheduler_started) {
    return;
  }
  u64 const now = machine->cpu.cycles_total;
  if (now <= machine->gpu_last_cycle) {
    return;
  }
  DCHECK(machine->timers_last_cycle == machine->gpu_last_cycle);
  u64 remaining = now - machine->gpu_last_cycle;
  while (remaining > 0) {
    bool const need_hblank = timers_needs_hblank(&machine->timers);
    bool const need_vblank =
        !need_hblank && timers_needs_vblank(&machine->timers);
    u32 to_event = 0xFFFFFFFFu;
    if (need_hblank) {
      to_event = gpu_next_scanline_cycles(&machine->gpu);
    } else if (need_vblank) {
      to_event = gpu_next_deadline_cycles(&machine->gpu, false);
    }
    if (to_event == 0u) {
      to_event = 1u;
    }
    if (to_event == 0xFFFFFFFFu || remaining < (u64)to_event) {
      while (remaining > 0) {
        u32 const chunk =
            remaining > 0x7FFFFFFFu ? 0x7FFFFFFFu : (u32)remaining;
        machine_advance_gpu(machine, chunk, nullptr, nullptr);
        raise_timer_interrupts(machine, chunk, 0, 0);
        remaining -= chunk;
      }
      break;
    }
    u32 hblank_ticks = 0;
    u32 vblank_ticks = 0;
    machine_advance_gpu(machine, to_event, &hblank_ticks, &vblank_ticks);
    u32 const before = to_event - 1u;
    if (before > 0) {
      raise_timer_interrupts(machine, before, 0, 0);
    }
    raise_timer_interrupts(machine, 1u, hblank_ticks, vblank_ticks);
    remaining -= to_event;
  }
  machine->gpu_last_cycle = now;
  machine->timers_last_cycle = now;
  machine_mark_deadlines(machine, MACHINE_DEVICE_GPU | MACHINE_DEVICE_TIMERS);
}

static void machine_sync_sio0(Machine* machine) {
  if (!machine->scheduler_started) {
    return;
  }
  u64 const now = machine->cpu.cycles_total;
  u64 const elapsed =
      now > machine->sio0_last_cycle ? now - machine->sio0_last_cycle : 0;
  u32 const delta = elapsed > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)elapsed;
  if ((machine->sio0.irq || machine->sio0.irq_wait_cycles != 0) &&
      sio0_step(&machine->sio0, delta)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_CONTROLLER);
  }
  machine->sio0_last_cycle = now;
  machine_mark_deadlines(machine, MACHINE_DEVICE_SIO0);
  machine_mark_irq(machine, MACHINE_IRQ_SIO0);
}

static void machine_sync_cdrom(Machine* machine) {
  if (!machine->scheduler_started) {
    return;
  }
  u64 const now = machine->cpu.cycles_total;
  // Materialize the SPU before CD state can start or stop a CD audio source,
  // so silent idle-batched intervals do not replay as audible CD frames.
  if (machine->spu_clock == SpuClock::Cycle) {
    machine_sync_spu(machine);
  }
  u64 remaining =
      now > machine->cdrom_last_cycle ? now - machine->cdrom_last_cycle : 0;
  do {
    u32 const chunk = remaining > 0x7FFFFFFFu ? 0x7FFFFFFFu : (u32)remaining;
    cdrom_advance(&machine->cdrom, chunk);
    remaining -= chunk;
  } while (remaining > 0);
  machine->cdrom_last_cycle = now;
  sync_cdrom_irq(machine);
  machine_mark_deadlines(machine, MACHINE_DEVICE_CDROM | MACHINE_DEVICE_SPU);
  machine_mark_irq(machine, MACHINE_IRQ_CDROM);
}

static void machine_sync_dma(Machine* machine) {
  if (!machine->scheduler_started) {
    return;
  }
  u64 const now = machine->cpu.cycles_total;
  if (now <= machine->dma_last_cycle) {
    return;
  }
  u32 const delta = (u32)(now - machine->dma_last_cycle);
  Dma* dma = &machine->dma;
  if (dma->delay_active || dma->mdec_wait_active || dma->irq_pending) {
    dma_tick(machine, delta);
  }
  machine->dma_last_cycle = now;
  machine_mark_deadlines(machine, MACHINE_DEVICE_DMA);
}

static void machine_sync_mdec(Machine* machine) {
  if (!machine->scheduler_started) {
    return;
  }
  u64 const now = machine->cpu.cycles_total;
  if (now <= machine->mdec_last_cycle) {
    return;
  }
  u32 const delta = (u32)(now - machine->mdec_last_cycle);
  if (machine->mdec.decoding) {
    mdec_step(&machine->mdec, delta);
  }
  machine->mdec_last_cycle = now;
  machine_mark_deadlines(machine, MACHINE_DEVICE_MDEC);
}

static void machine_sync_spu(Machine* machine) {
  if (!machine->scheduler_started) {
    return;
  }
  u64 const now = machine->cpu.cycles_total;
  if (now <= machine->spu_last_cycle) {
    return;
  }
  if (machine->spu_clock == SpuClock::Cycle) {
    u32 const delta = (u32)(now - machine->spu_last_cycle);
    spu_step(&machine->spu, delta);
    sync_spu_irq(machine);
  }
  machine->spu_last_cycle = now;
  machine_mark_deadlines(machine, MACHINE_DEVICE_SPU);
  machine_mark_irq(machine, MACHINE_IRQ_SPU);
}

#if defined(_MSC_VER)
static u64 profile_rdtsc() { return __rdtsc(); }
#elif defined(__x86_64__) || defined(__i386__)
static u64 profile_rdtsc() { return __builtin_ia32_rdtsc(); }
#else
static u64 profile_rdtsc() { return os_time_ns(); }
#endif

static u64 profile_tsc_hz = 0;
static bool profile_host_clock = false;

u64 machine_profile_tsc_hz() {
  // QPC is a VM exit on some hosts, which makes it useless for whole-frame
  // profiling: the timer would dominate the profile. The invariant TSC is a
  // single instruction; calibrate it once against os_time_ns.
#if defined(_MSC_VER) || defined(__x86_64__) || defined(__i386__)
  if (profile_tsc_hz == 0 && !profile_host_clock) {
    u64 host_start = os_time_ns();
    u64 tsc_start = profile_rdtsc();
    u64 host_end = host_start;
    while (host_end - host_start < 5'000'000ull) {
      host_end = os_time_ns();
    }
    u64 tsc_end = profile_rdtsc();
    u64 host_delta = host_end - host_start;
    u64 tsc_delta = tsc_end - tsc_start;
    if (host_delta == 0 || tsc_delta == 0) {
      profile_host_clock = true;
    } else {
      profile_tsc_hz = tsc_delta * 1'000'000'000ull / host_delta;
      if (profile_tsc_hz == 0) {
        profile_host_clock = true;
      }
    }
  }
#endif
  if (profile_host_clock || profile_tsc_hz == 0) {
    return 1'000'000'000ull;
  }
  return profile_tsc_hz;
}

u64 machine_profile_now_ticks() {
  if (profile_host_clock) {
    return os_time_ns();
  }
  return profile_rdtsc();
}

u64 machine_profile_now_ns() {
  u64 hz = machine_profile_tsc_hz();
  u64 ticks = machine_profile_now_ticks();
  return ticks / hz * 1'000'000'000ull + (ticks % hz) * 1'000'000'000ull / hz;
}

u32 machine_step(Machine* machine) {
  DCHECK(machine);

  MachineProfile* profile = machine->profile;
  ExecutionStats* stats = machine->cache.stats;
  if (stats != nullptr && stats->now_ticks == nullptr) {
    stats = nullptr;
  }
  u64 t0 = profile ? machine_profile_now_ns() : 0;
  u32 stats_pc = stats ? machine->cpu.pc : 0;
  u64 stats_start_ns = stats ? stats->now_ticks() : 0;

  u32 cycles = cpu_step(&machine->cpu, &machine->bus);
  u64 t1 = profile ? machine_profile_now_ns() : 0;
  if (stats != nullptr) {
    stats->precise_ticks += stats->now_ticks() - stats_start_ns;
    stats->precise_cycles += cycles;
    if (bus_fetch_is_ram(&machine->bus, stats_pc)) {
      stats->ram_cycles += cycles;
    } else if (bus_fetch_is_bios(&machine->bus, stats_pc)) {
      stats->bios_cycles += cycles;
    } else {
      u32 paddr = stats_pc & 0x1FFFFFFFu;
      if (paddr < 0x10000u) {
        stats->low_ram_cycles += cycles;
      } else if (paddr >= BUS_SCRATCH_BASE &&
                 paddr < BUS_SCRATCH_BASE + BUS_SCRATCH_SIZE) {
        stats->scratch_cycles += cycles;
      } else {
        stats->other_cycles += cycles;
      }
    }
  }

  // DMA starts are visible on the instruction that requests them.
  if (machine->dma.pending_mask != 0) [[unlikely]] {
    dma_run_pending(machine);
  }
  u64 t2 = profile ? machine_profile_now_ns() : 0;

  u32 hblank_before = machine->gpu.hblank_count;
  u32 vblank_before = machine->gpu.vblank_count;
  // Inline the common no-scanline GPU step; the slow path still handles
  // every crossed scanline. ps1_docs/gpu/timings.md
  Gpu* gpu = &machine->gpu;
  u64 const next_half = gpu->line_accumulator + (u64)cycles * 2u;
  bool vblank_started;
  if (next_half < (u64)gpu->line_half_cycles) [[likely]] {
    gpu->line_accumulator = next_half;
    vblank_started = false;
  } else {
    vblank_started = gpu_step(gpu, cycles);
  }
  if (vblank_started) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_VBLANK);
    spu_flush(&machine->spu);
  }
  u32 hblank_ticks = machine->gpu.hblank_count - hblank_before;
  u32 vblank_ticks = machine->gpu.vblank_count - vblank_before;
  u64 t3 = profile ? machine_profile_now_ns() : 0;

  // The three timer state machines are the expensive part of the per-step
  // fan-out, so they advance on the batch boundary with the cycles and hblank
  // events they are owed. Every other device stays on instruction time, which
  // keeps command handshakes and IRQ edges exact. When a timer depends on GPU
  // edges (hblank source or gating), advance it per instruction so the edge
  // lands on the instruction that produced it.
  machine->device_cycles += cycles;
  machine->device_hblank_ticks += hblank_ticks;
  machine->device_vblank_ticks += vblank_ticks;
  bool const timer_gpu_sync = timers_needs_hblank(&machine->timers) ||
                              timers_needs_vblank(&machine->timers);
  if (timer_gpu_sync || machine->device_cycles >= MACHINE_DEVICE_BATCH_CYCLES) {
    u32 batch = machine->device_cycles;
    u32 batch_hblank_ticks = machine->device_hblank_ticks;
    u32 batch_vblank_ticks = machine->device_vblank_ticks;
    machine->device_cycles = 0;
    machine->device_hblank_ticks = 0;
    machine->device_vblank_ticks = 0;
    raise_timer_interrupts(machine, batch, batch_hblank_ticks,
                           batch_vblank_ticks);
  }
  u64 t4 = profile ? machine_profile_now_ns() : 0;

  sync_gpu_irq(machine);
  // SIO steps are no-ops when no request is pending or maturing.
  if ((machine->sio0.irq || machine->sio0.irq_wait_cycles != 0) &&
      sio0_step(&machine->sio0, cycles)) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_CONTROLLER);
  }
  if (machine->sio1.irq) {
    interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_SIO);
  }
  if (machine->dma.delay_active || machine->dma.mdec_wait_active ||
      machine->dma.irq_pending) {
    dma_tick(machine, cycles);
  }
  if (machine->mdec.decoding) {
    mdec_step(&machine->mdec, cycles);
  }
  if (machine->spu_clock == SpuClock::Cycle) {
    // Inline the sample-clock accumulation; spu_step runs only on the tick.
    machine->spu.cycle_accum += cycles;
    if (machine->spu.cycle_accum >= SPU_SAMPLE_CYCLES) {
      spu_step(&machine->spu, 0);
    }
  }
  if (cdrom_step_active(&machine->cdrom)) {
    cdrom_step(&machine->cdrom, cycles);
  }
  sync_cdrom_irq(machine);
  sync_spu_irq(machine);
  if (((machine->interrupts.status & machine->interrupts.mask) != 0) !=
      (machine->interrupts.cpu_line != 0)) {
    interrupts_update_cpu(&machine->interrupts, &machine->cpu);
  }
  machine->bus.immediate = false;
  machine->scheduler_started = false;
  machine->watch_ack = false;
  u64 t5 = profile ? machine_profile_now_ns() : 0;

  if (profile) {
    profile->cpu_ns += t1 - t0;
    profile->device_ns += (t2 - t1) + (t5 - t4);
    profile->gpu_ns += t3 - t2;
    profile->timer_ns += t4 - t3;
  }
  return cycles;
}

struct MachineDeadlines {
  u64 gpu;
  u64 timers;
  u64 sio0;
  u64 cdrom;
  u64 dma;
  u64 spu;
  u64 mdec;
  u64 trace;
};

inline constexpr u64 MACHINE_NO_DEADLINE = ~(u64)0;

static u64 device_deadline(u64 last_cycle, u32 delta) {
  if (delta == 0xFFFFFFFFu) {
    return MACHINE_NO_DEADLINE;
  }
  return last_cycle + (u64)delta;
}

// Deadlines are absolute and anchored to each device's cursor, so a block that
// overshoots one is serviced with the true elapsed delta and cannot drift.
static u64 machine_raw_deadline_gpu(Machine const* machine) {
  bool const need_hblank = timers_needs_hblank(&machine->timers);
  return machine->gpu_last_cycle +
         (u64)gpu_next_deadline_cycles(&machine->gpu, need_hblank);
}

static u64 machine_raw_deadline_timers(Machine const* machine) {
  return device_deadline(machine->timers_last_cycle,
                         timers_next_event_cycles(&machine->timers));
}

static u64 machine_raw_deadline_sio0(Machine const* machine) {
  return device_deadline(machine->sio0_last_cycle,
                         sio0_next_event_cycles(&machine->sio0));
}

static u64 machine_raw_deadline_cdrom(Machine const* machine) {
  return device_deadline(machine->cdrom_last_cycle,
                         cdrom_next_event_cycles(&machine->cdrom));
}

static u64 machine_raw_deadline_dma(Machine const* machine) {
  return device_deadline(machine->dma_last_cycle,
                         dma_next_event_cycles(&machine->dma));
}

static u64 machine_raw_deadline_spu(Machine const* machine) {
  if (machine->spu_clock != SpuClock::Cycle) {
    return MACHINE_NO_DEADLINE;
  }
  return device_deadline(machine->spu_last_cycle,
                         spu_next_observable_cycles(&machine->spu));
}

static u64 machine_raw_deadline_mdec(Machine const* machine) {
  return device_deadline(machine->mdec_last_cycle,
                         mdec_next_event_cycles(&machine->mdec));
}

static u64 machine_raw_deadline_trace(Machine const* machine) {
  return machine->trace_dev
             ? machine->trace_last_cycle + MACHINE_DEVICE_BATCH_CYCLES
             : MACHINE_NO_DEADLINE;
}

static MachineDeadlines machine_deadlines_full(Machine const* machine) {
  return {
      machine_raw_deadline_gpu(machine),
      machine_raw_deadline_timers(machine),
      machine_raw_deadline_sio0(machine),
      machine_raw_deadline_cdrom(machine),
      machine_raw_deadline_dma(machine),
      machine_raw_deadline_spu(machine),
      machine_raw_deadline_mdec(machine),
      machine_raw_deadline_trace(machine),
  };
}

static u64 clamp_deadline(u64 deadline, u64 now) {
  return deadline < now ? now : deadline;
}

// Recompute only device deadlines whose inputs changed since the last call.
// Service functions, device accesses, and mode changes set the dirty bits.
static MachineDeadlines machine_deadlines(Machine* machine) {
  u64 const now = machine->cpu.cycles_total;
  u32 const dirty = machine->deadline_dirty;
  if ((dirty & MACHINE_DEVICE_GPU) != 0) {
    machine->deadline_gpu = machine_raw_deadline_gpu(machine);
  }
  if ((dirty & MACHINE_DEVICE_TIMERS) != 0) {
    machine->deadline_timers = machine_raw_deadline_timers(machine);
  }
  if ((dirty & MACHINE_DEVICE_SIO0) != 0) {
    machine->deadline_sio0 = machine_raw_deadline_sio0(machine);
  }
  if ((dirty & MACHINE_DEVICE_CDROM) != 0) {
    machine->deadline_cdrom = machine_raw_deadline_cdrom(machine);
  }
  if ((dirty & MACHINE_DEVICE_DMA) != 0) {
    machine->deadline_dma = machine_raw_deadline_dma(machine);
  }
  if ((dirty & MACHINE_DEVICE_SPU) != 0) {
    machine->deadline_spu = machine_raw_deadline_spu(machine);
  }
  if ((dirty & MACHINE_DEVICE_MDEC) != 0) {
    machine->deadline_mdec = machine_raw_deadline_mdec(machine);
  }
  if ((dirty & MACHINE_DEVICE_TRACE) != 0) {
    machine->deadline_trace = machine_raw_deadline_trace(machine);
  }
  machine->deadline_dirty = 0;

  MachineDeadlines const cached{
      machine->deadline_gpu,    machine->deadline_timers,
      machine->deadline_sio0,   machine->deadline_cdrom,
      machine->deadline_dma,    machine->deadline_spu,
      machine->deadline_mdec,   machine->deadline_trace,
  };
  if (machine->scheduler_validate) {
    MachineDeadlines const full = machine_deadlines_full(machine);
    CHECK(cached.gpu == full.gpu && cached.timers == full.timers &&
          cached.sio0 == full.sio0 && cached.cdrom == full.cdrom &&
          cached.dma == full.dma && cached.spu == full.spu &&
          cached.mdec == full.mdec && cached.trace == full.trace);
  }
  return {
      clamp_deadline(cached.gpu, now),
      clamp_deadline(cached.timers, now),
      clamp_deadline(cached.sio0, now),
      clamp_deadline(cached.cdrom, now),
      clamp_deadline(cached.dma, now),
      clamp_deadline(cached.spu, now),
      clamp_deadline(cached.mdec, now),
      clamp_deadline(cached.trace, now),
  };
}

static void machine_service_immediate(Machine* machine) {
  // Consume the time owed to an earlier transfer before a new start, then
  // anchor the new transfer's delay at this cycle.
  machine_sync_dma(machine);
  dma_run_pending(machine);
  machine->dma_last_cycle = machine->cpu.cycles_total;
  // DMA channels move data through GPU, SPU, MDEC, and CD-ROM state.
  machine_mark_deadlines(machine, MACHINE_DEVICE_DMA | MACHINE_DEVICE_GPU |
                                      MACHINE_DEVICE_SPU | MACHINE_DEVICE_MDEC |
                                      MACHINE_DEVICE_CDROM);

  // A device register write can make queued CD-ROM work runnable immediately
  // (for example clearing a visible cause); process zero-time transitions.
  machine_sync_cdrom(machine);

  // Device writes can change levels immediately; refresh every source and the
  // CPU interrupt line before returning to the scheduled loop.
  sync_gpu_irq(machine);
  sync_cdrom_irq(machine);
  sync_spu_irq(machine);
  sync_sio_irqs(machine);
  machine->irq_dirty = 0;
  machine->bus.immediate = false;
  u32 const line_before = machine->interrupts.cpu_line;
  interrupts_update_cpu(&machine->interrupts, &machine->cpu);
  if (machine->interrupts.cpu_line != line_before) {
    cpu_refresh_irq_pending(&machine->cpu);
  }
}

static void machine_service_due(Machine* machine, MachineDeadlines deadlines) {
  u64 const now = machine->cpu.cycles_total;
  MachineProfile* profile = machine->profile;
  if (profile) {
    profile->services++;
  }
  u32 const status_before = machine->interrupts.status;
  u32 const cpu_line_before = machine->interrupts.cpu_line;

  bool const gpu_due = deadlines.gpu <= now;
  bool const timers_due = deadlines.timers <= now;
  bool const gpu_service_due = gpu_due || timers_due;
  bool const sio0_due = deadlines.sio0 <= now;
  bool const cdrom_due = deadlines.cdrom <= now;
  bool const dma_due = deadlines.dma <= now;
  bool const spu_due = deadlines.spu <= now;
  bool const mdec_due = deadlines.mdec <= now;

  if (gpu_service_due) {
    if (profile) {
      if (gpu_due) {
        profile->service_gpu++;
      }
      if (timers_due) {
        profile->service_timers++;
      }
    }
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    machine_sync_gpu_timers(machine);
    if (profile) {
      profile->gpu_ns += machine_profile_now_ns() - t0;
    }
  }
  if (sio0_due) {
    if (profile) {
      profile->service_sio0++;
    }
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    machine_sync_sio0(machine);
    if (profile) {
      profile->slow_sio_ns += machine_profile_now_ns() - t0;
    }
  }
  if (cdrom_due) {
    if (profile) {
      profile->service_cdrom++;
    }
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    machine_sync_cdrom(machine);
    if (profile) {
      profile->slow_cd_ns += machine_profile_now_ns() - t0;
    }
  }
  // MDEC before DMA so a DMA deadline at the same cycle sees fresh output.
  if (mdec_due) {
    if (profile) {
      profile->service_mdec++;
    }
    machine_sync_mdec(machine);
  }
  if (dma_due) {
    if (profile) {
      profile->service_dma++;
    }
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    machine_sync_dma(machine);
    if (profile) {
      profile->dma_ns += machine_profile_now_ns() - t0;
    }
  }
  if (spu_due) {
    if (profile) {
      profile->service_spu++;
    }
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    machine_sync_spu(machine);
    if (profile) {
      profile->spu_ns += machine_profile_now_ns() - t0;
    }
  }
  if (deadlines.trace <= now && profile) {
    profile->service_trace++;
  }

  // Only re-evaluate interrupt sources whose device was serviced or whose
  // register/state handler marked them dirty.
  u32 const irq_dirty = machine->irq_dirty;
  if (gpu_service_due || (irq_dirty & MACHINE_IRQ_GPU) != 0) {
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    sync_gpu_irq(machine);
    if (profile) {
      profile->sync_gpu_ns += machine_profile_now_ns() - t0;
    }
  }
  if (cdrom_due || (irq_dirty & MACHINE_IRQ_CDROM) != 0) {
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    sync_cdrom_irq(machine);
    if (profile) {
      profile->sync_cd_ns += machine_profile_now_ns() - t0;
    }
  }
  if (spu_due || (irq_dirty & MACHINE_IRQ_SPU) != 0) {
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    sync_spu_irq(machine);
    if (profile) {
      profile->sync_spu_ns += machine_profile_now_ns() - t0;
    }
  }
  if (sio0_due || (irq_dirty & (MACHINE_IRQ_SIO0 | MACHINE_IRQ_SIO1)) != 0) {
    u64 const t0 = profile ? machine_profile_now_ns() : 0;
    sync_sio_irqs(machine);
    if (profile) {
      profile->sync_irq_ns += machine_profile_now_ns() - t0;
    }
  }
  if (machine->scheduler_validate) {
    sync_gpu_irq(machine);
    sync_cdrom_irq(machine);
    sync_spu_irq(machine);
    sync_sio_irqs(machine);
  }
  machine->irq_dirty = 0;

  u64 const t_irq = profile ? machine_profile_now_ns() : 0;
  bool const status_changed = machine->interrupts.status != status_before;
  bool const level = (machine->interrupts.status & machine->interrupts.mask) != 0;
  bool const line = machine->interrupts.cpu_line != 0;
  if (status_changed || level != line) {
    interrupts_update_cpu(&machine->interrupts, &machine->cpu);
    if (machine->interrupts.cpu_line != cpu_line_before) {
      cpu_refresh_irq_pending(&machine->cpu);
    }
  }
  if (profile) {
    profile->sync_irq_ns += machine_profile_now_ns() - t_irq;
  }
}

u64 machine_run(Machine* machine, u64 cycle_limit, bool stop_on_frame) {
  CHECK(machine);

  // Switching from precise stepping means the device cursors are stale.
  // Start a fresh scheduled session at the current cycle.
  if (!machine->scheduler_started) {
    // Flush the precise path's residual timer batch before resyncing, or
    // those sub-batch owed cycles would be skipped.
    if (machine->device_cycles > 0) {
      raise_timer_interrupts(machine, machine->device_cycles,
                             machine->device_hblank_ticks,
                             machine->device_vblank_ticks);
      machine->device_cycles = 0;
      machine->device_hblank_ticks = 0;
      machine->device_vblank_ticks = 0;
    }
    u64 now = machine->cpu.cycles_total;
    machine->gpu_last_cycle = now;
    machine->timers_last_cycle = now;
    machine->sio0_last_cycle = now;
    machine->cdrom_last_cycle = now;
    machine->dma_last_cycle = now;
    machine->spu_last_cycle = now;
    machine->mdec_last_cycle = now;
    machine->trace_last_cycle = now;
    machine->deadline_dirty = MACHINE_DEVICE_ALL;
    machine->irq_dirty = MACHINE_IRQ_ALL;
    machine->scheduler_started = true;
  }

  u64 start = machine->cpu.cycles_total;
  u64 end = start + cycle_limit;
  CpuWatch watch{machine->watch_pc, machine->watch_count, &machine->watch_ack,
                 machine->watch_hash};
  bool session_active = false;

  for (;;) {
    u64 now = machine->cpu.cycles_total;
    if (now >= end) {
      break;
    }
    if (!session_active) {
      cpu_run_session_begin(&machine->cpu, &machine->bus, &machine->cache,
                            watch);
      session_active = true;
    }

    // Sampled once per device deadline (at most every
    // MACHINE_DEVICE_BATCH_CYCLES via the trace deadline), which is
    // fine-grained enough to expose a polling loop without touching the CPU's
    // inner block loop.
    TraceDev* trace = machine->trace_dev;
    if (trace) {
      u32 field = machine->gpu.field_index;
      if (field > trace->field) {
        trace_dev_field_end(trace);
      } else if (field == trace->field) {
        trace_dev_sample(trace, field, machine->cpu.pc);
      }
      machine->trace_last_cycle = now;
      machine_mark_deadlines(machine, MACHINE_DEVICE_TRACE);
    }

    MachineDeadlines deadlines = machine_deadlines(machine);
    u64 target = deadlines.gpu;
    if (deadlines.timers < target) {
      target = deadlines.timers;
    }
    if (deadlines.sio0 < target) {
      target = deadlines.sio0;
    }
    if (deadlines.cdrom < target) {
      target = deadlines.cdrom;
    }
    if (deadlines.dma < target) {
      target = deadlines.dma;
    }
    if (deadlines.spu < target) {
      target = deadlines.spu;
    }
    if (deadlines.mdec < target) {
      target = deadlines.mdec;
    }
    if (deadlines.trace < target) {
      target = deadlines.trace;
    }
    if (end < target) {
      target = end;
    }

    u64 cpu_start_ns = machine->profile ? machine_profile_now_ns() : 0;
    CpuRunStop stop = cpu_run_prepared(&machine->cpu, &machine->bus,
                                       &machine->cache, target, watch);
    u64 cpu_end_ns = machine->profile ? machine_profile_now_ns() : 0;
    if (stop == CpuRunStop::CacheInvalidated) {
      // Mapping/code-generation change: drop this JIT binding and let the next
      // iteration begin a fresh session with reconciled compiled code.
      cpu_run_session_end(&machine->cpu, &machine->bus, &machine->cache);
      session_active = false;
      continue;
    }
    if (stop == CpuRunStop::WatchPc) {
      // A watch stop is an observation boundary, not a device boundary.
      // Service any deadline the CPU has already passed so frequent
      // observation PCs (the BIOS TTY sites) cannot starve the GPU.
      machine_service_due(machine, machine_deadlines(machine));
      if (machine->profile) {
        machine->profile->cpu_ns += cpu_end_ns - cpu_start_ns;
      }
      break;
    }
    if (stop == CpuRunStop::Immediate) {
      machine_service_immediate(machine);
      if (machine->profile) {
        machine->profile->cpu_ns += cpu_end_ns - cpu_start_ns;
      }
      if (stop_on_frame && machine->gpu.frame_ready) {
        break;
      }
      continue;
    }

    machine_service_due(machine, deadlines);
    if (machine->profile) {
      machine->profile->cpu_ns += cpu_end_ns - cpu_start_ns;
    }
    if (stop_on_frame && machine->gpu.frame_ready) {
      break;
    }
  }
  if (session_active) {
    cpu_run_session_end(&machine->cpu, &machine->bus, &machine->cache);
  }
  if (machine->spu_clock == SpuClock::Cycle) {
    u32 const status_before = machine->interrupts.status;
    u32 const line_before = machine->interrupts.cpu_line;
    machine_sync_spu(machine);
    bool const level =
        (machine->interrupts.status & machine->interrupts.mask) != 0;
    bool const line = machine->interrupts.cpu_line != 0;
    if (machine->interrupts.status != status_before || level != line) {
      interrupts_update_cpu(&machine->interrupts, &machine->cpu);
      if (machine->interrupts.cpu_line != line_before) {
        cpu_refresh_irq_pending(&machine->cpu);
      }
    }
    machine->irq_dirty &= ~MACHINE_IRQ_SPU;
  }
  return machine->cpu.cycles_total - start;
}
