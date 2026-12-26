#include "dma.h"

#include "machine.h"

#include "log.h"

#include <bit>

enum : u32 {
  DMA_CHANNEL_REG_MADR_OFFSET = 0x0,
  DMA_CHANNEL_REG_BCR_OFFSET = 0x4,
  DMA_CHANNEL_REG_CHCR_OFFSET = 0x8,
  DMA_CHANNEL_REG_CHCR_MIRROR_OFFSET = 0xC,
  DMA_CHANNEL_REG_MASK = 0xC,
  DMA_ADDRESS_MASK = 0x00FFFFFFu,
  DMA_END_NODE = 0x00FFFFFFu,
  DMA_ADDRESS_SPACE_SIZE = 0x01000000u,
  DMA_DPCR_CHANNEL_BITS = 4u,
  DMA_DPCR_ENABLE_BIT = 3u,
  DMA_WORD_BYTES = 4u,
  DMA_WORD_ALIGN_MASK = 3u,
  DMA_STEP_FORWARD = 4u,
  DMA_STEP_BACKWARD = 0xFFFFFFFCu,
  DMA_BCR_BLOCK_SIZE_MASK = 0xFFFFu,
  DMA_BCR_BLOCK_COUNT_SHIFT = 16,
  DMA_BCR_FIELD_WRAP = 0x10000u,
  DMA_NODE_COUNT_SHIFT = 24,
  DMA_SYNC_MANUAL = 0,
  DMA_SYNC_REQUEST = 1,
  DMA_SYNC_LINKED_LIST = 2,
  DMA_SYNC_RESERVED = 3,
  DMA_CHCR_OTC_WRITABLE = 0x51000000u,
  DMA_CHCR_OTC_PAUSE = 1u << 30,
  DMA_CHCR_OTC_IDLE = 0x00000002u,
  DMA_DICR_WRITABLE = 0x00FF807Fu,
  DMA_GP0_ADDRESS = 0x1F801810u,
  DMA_GPU_WORD_BUDGET = 1u << 20,
  DMA_GPU_NODE_BUDGET = 1u << 20,
  DMA_GPU_BATCH_MAX_WORDS = 4096u,
  DMA_CDROM_WORD_BUDGET = 1u << 20,
  DMA_SPU_WORD_BUDGET = 1u << 20,
  DMA_SPU_CYCLES_PER_WORD = 16,
  DMA_IRQ_BASE_DELAY = 64u,
  DMA_IRQ_MIN_DELAY = 256u,
  DMA_SPU_MIN_DELAY = 256u,
  // Re-check interval while an MDEC-out transfer waits for decoded output.
  DMA_MDEC_RECHECK_CYCLES = 64,
  DMA_NO_EVENT_CYCLES = 0xFFFFFFFFu,
};

static u32 channel_flag_bit(u32 channel) { return 1u << (24u + channel); }

static u32 channel_mask_bit(u32 channel) { return 1u << (16u + channel); }

static void dma_set_pending(Dma* dma, u32 channel, bool pending) {
  u32 const bit = 1u << channel;
  if (pending) {
    dma->pending_mask |= bit;
  } else {
    dma->pending_mask &= ~bit;
  }
}

static bool dma_channel_has_start_bit(u32 channel) {
  switch (channel) {
  case DMA_CHANNEL_GPU:
  case DMA_CHANNEL_CDROM:
  case DMA_CHANNEL_SPU:
  case DMA_CHANNEL_MDEC_IN:
  case DMA_CHANNEL_MDEC_OUT:
    return true;
  default:
    return false;
  }
}

static u64 min_u64(u64 a, u64 b) { return a < b ? a : b; }

static u32 dma_advance_address(u32 address, u32 delta) {
  return (address + delta) & DMA_ADDRESS_MASK;
}

// SyncMode 1 consumes the block count (and walks MADR) as it transfers.
static void dma_complete_sync1(DmaChannel* ch, bool sync1, u32 addr,
                               bool bus_error) {
  if (sync1 && !bus_error) {
    ch->madr = addr;
    ch->bcr &= DMA_BCR_BLOCK_SIZE_MASK;
  }
}

static DmaChannel* dma_channel_for_offset(Dma* dma, u32 offset, u32* reg,
                                          u32* channel_index = nullptr) {
  u32 const channel = offset / DMA_CHANNEL_STRIDE;
  DCHECK(channel < DMA_CHANNEL_COUNT);
  if (channel_index) {
    *channel_index = channel;
  }
  u32 r = offset & DMA_CHANNEL_REG_MASK;
  if (r == DMA_CHANNEL_REG_CHCR_MIRROR_OFFSET) {
    r = DMA_CHANNEL_REG_CHCR_OFFSET;
  }
  *reg = r;
  return &dma->channel[channel];
}

// DICR.bit31 is a readonly summary flag recomputed from the bus error and the
// enabled channel flags. ps1_docs/system/dmachannels.md
static void dma_update_master_flag(Dma* dma) {
  bool master = (dma->interrupt & DMA_DICR_BUS_ERROR) != 0 ||
                ((dma->interrupt & DMA_DICR_MASTER_ENABLE) != 0 &&
                 (dma->interrupt & DMA_DICR_CHANNEL_FLAGS) != 0);
  if (master) {
    dma->interrupt |= DMA_DICR_MASTER_FLAG;
  } else {
    dma->interrupt &= ~DMA_DICR_MASTER_FLAG;
  }
}

static bool master_flag_rose(u32 before, u32 after) {
  return (before & DMA_DICR_MASTER_FLAG) == 0 &&
         (after & DMA_DICR_MASTER_FLAG) != 0;
}

void dma_reset(Dma* dma) {
  DCHECK(dma);
  mem_zero(dma, (iz)sizeof(*dma));
  dma->control = DMA_DPCR_RESET;
  dma->channel[DMA_CHANNEL_OTC].chcr = DMA_CHCR_OTC_IDLE;
}

static bool dma_channel_enabled(Dma* dma, u32 channel) {
  DCHECK(dma);
  CHECK(channel < DMA_CHANNEL_COUNT);
  return (dma->control &
          (1u << (channel * DMA_DPCR_CHANNEL_BITS + DMA_DPCR_ENABLE_BIT))) != 0;
}

u32 dma_read(Dma* dma, u32 offset, u32 width) {
  DCHECK(dma);
  u32 value = 0;

  if (offset < DMA_DPCR_OFFSET) {
    u32 reg = 0;
    DmaChannel* ch = dma_channel_for_offset(dma, offset, &reg);
    switch (reg) {
    case DMA_CHANNEL_REG_MADR_OFFSET:
      value = ch->madr;
      break;
    case DMA_CHANNEL_REG_BCR_OFFSET:
      value = ch->bcr;
      break;
    case DMA_CHANNEL_REG_CHCR_OFFSET:
      value = ch->chcr;
      break;
    default:
      break;
    }
  } else if ((offset & ~3u) == DMA_DPCR_OFFSET) {
    value = dma->control;
  } else if ((offset & ~3u) == DMA_DICR_OFFSET) {
    value = dma->interrupt;
  }

  u32 shift = (offset & DMA_WORD_ALIGN_MASK) * 8u;
  return (value >> shift) & width_mask(width);
}

bool dma_write(Dma* dma, u32 offset, u32 value, u32 width) {
  DCHECK(dma);
  (void)width;

  if (offset < DMA_DPCR_OFFSET) {
    u32 reg = 0;
    u32 channel = 0;
    DmaChannel* ch = dma_channel_for_offset(dma, offset, &reg, &channel);
    switch (reg) {
    case DMA_CHANNEL_REG_MADR_OFFSET:
      ch->madr = value & DMA_ADDRESS_MASK;
      break;
    case DMA_CHANNEL_REG_BCR_OFFSET:
      ch->bcr = value;
      break;
    case DMA_CHANNEL_REG_CHCR_OFFSET:
      if (channel == DMA_CHANNEL_OTC) {
        ch->chcr = (value & DMA_CHCR_OTC_WRITABLE) | DMA_CHCR_OTC_IDLE;
        bool const start = (ch->chcr & (DMA_CHCR_START | DMA_CHCR_FORCE)) ==
                           (DMA_CHCR_START | DMA_CHCR_FORCE);
        dma_set_pending(dma, channel, start);
      } else {
        ch->chcr = value;
        if (dma_channel_has_start_bit(channel)) {
          dma_set_pending(dma, channel, ch->chcr_start != 0);
          if (channel == DMA_CHANNEL_MDEC_OUT && ch->chcr_start == 0) {
            dma->mdec_wait_active = false;
            dma->mdec_wait_cycles = 0;
          }
        }
      }
      break;
    default:
      break;
    }
    return false;
  }

  if ((offset & ~3u) == DMA_DPCR_OFFSET) {
    // ps1_docs/system/dmachannels.md: all 32 bits read back, including the
    // no-effect bit 31.
    dma->control = value;
    return false;
  }

  if ((offset & ~3u) == DMA_DICR_OFFSET) {
    u32 before = dma->interrupt;
    u32 stored = (before & ~DMA_DICR_WRITABLE) | (value & DMA_DICR_WRITABLE);
    // Channel flags are write-1-to-clear.
    stored &= ~(value & DMA_DICR_CHANNEL_FLAGS);
    dma->interrupt = stored;
    dma_update_master_flag(dma);
    return master_flag_rose(before, dma->interrupt);
  }

  return false;
}

static bool dma_set_channel_flag(Dma* dma, u32 channel) {
  DCHECK(dma);
  CHECK(channel < DMA_CHANNEL_COUNT);

  u32 before = dma->interrupt;
  if ((dma->interrupt & channel_mask_bit(channel)) != 0 &&
      (dma->interrupt & DMA_DICR_MASTER_ENABLE) != 0) {
    dma->interrupt |= channel_flag_bit(channel);
    dma_update_master_flag(dma);
  }
  return master_flag_rose(before, dma->interrupt);
}

static bool dma_set_bus_error(Dma* dma) {
  DCHECK(dma);
  u32 before = dma->interrupt;
  dma->interrupt |= DMA_DICR_BUS_ERROR;
  dma_update_master_flag(dma);
  return master_flag_rose(before, dma->interrupt);
}

static void dma_finish_channel(Machine* machine, u32 channel, bool bus_error,
                               u32 words) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[channel];

  if (channel == DMA_CHANNEL_OTC) {
    // OTC start and force clear on completion; the pause bit and the
    // hardwired bit 1 remain. ps1_docs/system/dmachannels.md
    ch->chcr = (ch->chcr & DMA_CHCR_OTC_PAUSE) | DMA_CHCR_OTC_IDLE;
  } else {
    ch->chcr_start = 0;
    ch->chcr_force = 0;
  }

  bool irq3 = dma_set_channel_flag(dma, channel);
  if (bus_error) {
    irq3 = dma_set_bus_error(dma) || irq3;
  }
  if (irq3 && !dma->irq_pending) {
    // ps1_docs/system/dmachannels.md: a GPU DMA takes about one cycle per
    // word plus fixed overhead. Keep the DICR flag immediate and defer the
    // CPU interrupt so it cannot preempt an exception handler's context
    // restore.
    u32 delay = words + DMA_IRQ_BASE_DELAY;
    if (delay < DMA_IRQ_MIN_DELAY) {
      delay = DMA_IRQ_MIN_DELAY;
    }
    dma->irq_delay = delay;
    dma->irq_pending = true;
  }
  dma_set_pending(dma, channel, false);
}

static bool dma_address_in_ram(Machine* machine, u32 address) {
  return (address & DMA_ADDRESS_MASK) < machine->bus.ram_mirror_size;
}

// DMA endpoints are either main RAM or a device. Once `dma_address_in_ram`
// accepts an address, the word lives in the RAM backing; mirrors wrap through
// the same mask the bus page table uses. Keeping the device side on `bus_*`
// preserves command decoding, side effects, and fault order.
static u8* dma_ram_byte(Machine* machine, u32 address) {
  return machine->bus.ram + (address & (BUS_RAM_SIZE - 1));
}

static u32 dma_ram_read_word(Machine* machine, u32 address) {
  u32 value = 0;
  mem_copy(&value, dma_ram_byte(machine, address), (iz)sizeof(value));
  return value;
}

static void dma_ram_write_word(Machine* machine, u32 address, u32 value) {
  mem_copy(dma_ram_byte(machine, address), &value, (iz)sizeof(value));
  code_cache_note_dma_ram_range(&machine->cache, &machine->bus, address, 1);
}

static bool dma_trace_active(Machine const* machine) {
  return machine->debug_trace != nullptr ||
         (machine->trace_dev != nullptr && !machine->trace_dev->finished);
}

static bool dma_gpu_write_word(Machine* machine, u32 word) {
  // A GP0 write cannot fault and needs no register decode. When neither trace
  // hook is attached, feed the word straight to the command decoder.
  if (!dma_trace_active(machine)) {
    gpu_gp0_write(&machine->gpu, word);
    return true;
  }
  bus_write32(&machine->bus, DMA_GP0_ADDRESS, word);
  return !machine->bus.fault;
}

static void dma_run_gpu_list(Machine* machine, bool to_device) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_GPU];

  u32 addr = (ch->madr & DMA_ADDRESS_MASK) & ~DMA_WORD_ALIGN_MASK;
  u32 nodes = 0;
  u32 words = 0;
  bool bus_error = false;

  for (;;) {
    if (++nodes > DMA_GPU_NODE_BUDGET) {
      bus_error = true;
      break;
    }
    if (!dma_address_in_ram(machine, addr)) {
      bus_error = true;
      break;
    }

    u32 header = dma_ram_read_word(machine, addr);

    u32 next = header & DMA_ADDRESS_MASK;
    u32 count = header >> DMA_NODE_COUNT_SHIFT;

    if (to_device) {
      for (u32 i = 0; i < count; i++) {
        if (++words > DMA_GPU_WORD_BUDGET) {
          bus_error = true;
          break;
        }
        addr = dma_advance_address(addr, DMA_STEP_FORWARD);
        if (!dma_address_in_ram(machine, addr)) {
          bus_error = true;
          break;
        }
        u32 word = dma_ram_read_word(machine, addr);
        if (!dma_gpu_write_word(machine, word)) {
          bus_error = true;
          break;
        }
      }
    } else {
      // Device-to-RAM linked lists follow the nodes but move no data
      // (ps1_docs/system/dmachannels.md).
      addr = dma_advance_address(addr, count * DMA_STEP_FORWARD);
    }

    if (bus_error) {
      break;
    }
    if (next == DMA_END_NODE) {
      ch->madr = DMA_END_NODE;
      break;
    }
    addr = next & ~DMA_WORD_ALIGN_MASK;
  }

  dma_finish_channel(machine, DMA_CHANNEL_GPU, bus_error, words);
}

static void dma_run_gpu_block(Machine* machine, bool to_device,
                              bool update_madr, u64 word_count) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_GPU];

  u32 addr = (ch->madr & DMA_ADDRESS_MASK) & ~DMA_WORD_ALIGN_MASK;
  u32 step = ch->chcr_step ? DMA_STEP_BACKWARD : DMA_STEP_FORWARD;
  u64 words = 0;
  bool bus_error = false;
  bool const batch_gpu = step == DMA_STEP_FORWARD && !dma_trace_active(machine);

  for (u64 i = 0; i < word_count;) {
    if (words >= DMA_GPU_WORD_BUDGET) {
      bus_error = true;
      break;
    }
    if (!dma_address_in_ram(machine, addr)) {
      bus_error = true;
      break;
    }

    if (batch_gpu) {
      // Feed a contiguous RAM run to the GP0 decoder in one call. The run
      // stays inside one 2 MiB RAM wrap and the per-channel word budget.
      u32 const ram_offset = addr & (BUS_RAM_SIZE - 1);
      u64 const ram_run = (BUS_RAM_SIZE - ram_offset) / DMA_WORD_BYTES;
      u64 const remaining = word_count - i;
      u64 const budget = DMA_GPU_WORD_BUDGET - words;
      u64 run = min_u64(remaining, budget);
      run = min_u64(run, ram_run);
      run = min_u64(run, DMA_GPU_BATCH_MAX_WORDS);
      if (run == 0) {
        bus_error = true;
        break;
      }
      if (to_device) {
        gpu_gp0_write_words(&machine->gpu,
                            (u32 const*)dma_ram_byte(machine, addr), (iz)run);
      } else {
        gpu_gp0_read_words(&machine->gpu, (u32*)dma_ram_byte(machine, addr),
                           (iz)run);
        code_cache_note_dma_ram_range(&machine->cache, &machine->bus, addr,
                                      (u32)run);
      }
      words += run;
      i += run;
      addr = dma_advance_address(addr, (u32)run * DMA_STEP_FORWARD);
      continue;
    }

    if (++words > DMA_GPU_WORD_BUDGET) {
      bus_error = true;
      break;
    }

    if (to_device) {
      u32 word = dma_ram_read_word(machine, addr);
      if (!dma_gpu_write_word(machine, word)) {
        bus_error = true;
        break;
      }
    } else {
      u32 word = bus_read32(&machine->bus, DMA_GP0_ADDRESS);
      dma_ram_write_word(machine, addr, word);
    }
    addr = dma_advance_address(addr, step);
    i++;
  }

  dma_complete_sync1(ch, update_madr, addr, bus_error);
  dma_finish_channel(machine, DMA_CHANNEL_GPU, bus_error,
                     word_count > 0xFFFFFFFFull ? 0xFFFFFFFFu
                                                : (u32)word_count);
}

static u32 dma_bcr_field(u32 field) {
  return field == 0 ? DMA_BCR_FIELD_WRAP : field;
}

static u64 dma_block_words(DmaChannel const* ch) {
  u32 sync = (u32)ch->chcr_sync;
  u32 blocks = (ch->bcr >> DMA_BCR_BLOCK_COUNT_SHIFT) & DMA_BCR_BLOCK_SIZE_MASK;
  u32 block_size = ch->bcr & DMA_BCR_BLOCK_SIZE_MASK;
  if (sync == DMA_SYNC_MANUAL) {
    return dma_bcr_field(block_size);
  }
  return (u64)dma_bcr_field(blocks) * dma_bcr_field(block_size);
}

static void dma_run_gpu(Machine* machine) {
  DmaChannel* ch = &machine->dma.channel[DMA_CHANNEL_GPU];
  u32 sync = (u32)ch->chcr_sync;
  bool to_device = ch->chcr_direction != 0;

  if (sync == DMA_SYNC_LINKED_LIST) {
    dma_run_gpu_list(machine, to_device);
    return;
  }

  if (sync == DMA_SYNC_RESERVED) {
    // The reserved mode locks up real hardware; complete it here instead
    // of stalling the interpreter indefinitely.
    dma_finish_channel(machine, DMA_CHANNEL_GPU, false, 0);
    return;
  }

  u64 word_count = dma_block_words(ch);
  dma_run_gpu_block(machine, to_device, sync == DMA_SYNC_REQUEST, word_count);
}

static void dma_run_otc(Machine* machine) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_OTC];

  u32 addr = (ch->madr & DMA_ADDRESS_MASK) & ~DMA_WORD_ALIGN_MASK;
  u32 count = ch->bcr & DMA_BCR_BLOCK_SIZE_MASK;
  if (count == 0) {
    count = DMA_BCR_FIELD_WRAP;
  }

  bool bus_error = false;
  for (u32 i = 0; i < count; i++) {
    if (!dma_address_in_ram(machine, addr)) {
      bus_error = true;
      break;
    }
    u32 next = i + 1 == count ? DMA_END_NODE
                              : dma_advance_address(addr, DMA_STEP_BACKWARD);
    dma_ram_write_word(machine, addr, next);
    addr = dma_advance_address(addr, DMA_STEP_BACKWARD);
  }

  dma_finish_channel(machine, DMA_CHANNEL_OTC, bus_error, count);
}

static void dma_run_cdrom(Machine* machine) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_CDROM];
  u32 sync = (u32)ch->chcr_sync;
  bool to_device = ch->chcr_direction != 0;

  if (to_device) {
    // The CD-ROM data port is read-only for DMA.
    dma_finish_channel(machine, DMA_CHANNEL_CDROM, false, 0);
    return;
  }

  u64 word_count = dma_block_words(ch);

  if (!machine->cdrom.data_request && !dma->cdrom_underflow_reported) {
    LOG_WARNING(Dma, "CD-ROM DMA started with no prepared sector");
    dma->cdrom_underflow_reported = true;
  }

  u32 addr = (ch->madr & DMA_ADDRESS_MASK) & ~DMA_WORD_ALIGN_MASK;
  u32 words = 0;
  bool bus_error = false;
  for (u64 i = 0; i < word_count; i++) {
    if (words >= DMA_CDROM_WORD_BUDGET) {
      bus_error = true;
      break;
    }
    if (!dma_address_in_ram(machine, addr)) {
      bus_error = true;
      break;
    }

    u32 word = cdrom_read_word(&machine->cdrom);
    dma_ram_write_word(machine, addr, word);

    addr = dma_advance_address(addr, DMA_STEP_FORWARD);
    words++;
  }
  // SyncMode 0 leaves MADR and BCR as written; SyncMode 1 walks them.
  dma_complete_sync1(ch, sync == DMA_SYNC_REQUEST, addr, bus_error);
  if (machine->cdrom.trace) {
    LOG_DEBUG(Cdrom, "dma {} words -> {:08x}", words, addr);
  }
  dma_finish_channel(machine, DMA_CHANNEL_CDROM, bus_error, words);
}

static bool dma_spu_mode_matches(Machine const* machine, bool to_device) {
  SpuTransferMode const mode = spu_transfer_mode(&machine->spu);
  return to_device ? mode == SpuTransferMode::DmaWrite
                   : mode == SpuTransferMode::DmaRead;
}

static void dma_run_spu(Machine* machine) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_SPU];
  u32 const sync = (u32)ch->chcr_sync;
  bool const to_device = ch->chcr_direction != 0;

  u64 word_count = dma_block_words(ch);

  // Data only moves while the SPU's applied transfer mode matches the
  // direction; the channel still completes so software cannot hang.
  bool const mode_ok = dma_spu_mode_matches(machine, to_device);

  u32 addr = (ch->madr & DMA_ADDRESS_MASK) & ~DMA_WORD_ALIGN_MASK;
  u32 words = 0;
  bool bus_error = false;
  u64 i = 0;
  while (i < word_count) {
    if (words >= DMA_SPU_WORD_BUDGET) {
      bus_error = true;
      break;
    }
    if (!dma_address_in_ram(machine, addr)) {
      bus_error = true;
      break;
    }

    if (mode_ok && (addr & DMA_WORD_ALIGN_MASK) == 0 &&
        !dma_trace_active(machine)) {
      u64 run = word_count - i;
      u64 const budget = DMA_SPU_WORD_BUDGET - words;
      run = min_u64(run, budget);
      u32 const ram_offset = addr & (BUS_RAM_SIZE - 1u);
      u64 const ram_words = (BUS_RAM_SIZE - ram_offset) / DMA_WORD_BYTES;
      run = min_u64(run, ram_words);
      u32 const addr24 = addr & DMA_ADDRESS_MASK;
      u32 const mirror = machine->bus.ram_mirror_size;
      u64 const mirror_words =
          addr24 < mirror ? (u64)(mirror - addr24) / DMA_WORD_BYTES : 0u;
      run = min_u64(run, mirror_words);
      u64 const wrap_words = (DMA_ADDRESS_SPACE_SIZE - addr24) / DMA_WORD_BYTES;
      run = min_u64(run, wrap_words);
      if (run > 0) {
        if (to_device) {
          u32 const* src = (u32 const*)(machine->bus.ram + ram_offset);
          spu_transfer_write_words(&machine->spu, src, (u32)run);
        } else {
          u32* dst = (u32*)(machine->bus.ram + ram_offset);
          spu_transfer_read_words(&machine->spu, dst, (u32)run);
          code_cache_note_dma_ram_range(&machine->cache, &machine->bus, addr,
                                        (u32)run);
        }
        addr = dma_advance_address(addr, (u32)run * DMA_STEP_FORWARD);
        words += (u32)run;
        i += run;
        continue;
      }
    }

    if (to_device) {
      if (mode_ok) {
        u32 word = dma_ram_read_word(machine, addr);
        spu_transfer_write_word(&machine->spu, word);
      }
    } else if (mode_ok) {
      u32 word = spu_transfer_read_word(&machine->spu);
      dma_ram_write_word(machine, addr, word);
    }

    addr = dma_advance_address(addr, DMA_STEP_FORWARD);
    words++;
    i++;
  }
  dma_complete_sync1(ch, sync == DMA_SYNC_REQUEST, addr, bus_error);

  dma_set_pending(dma, DMA_CHANNEL_SPU, false);
  dma->delay_channel = DMA_CHANNEL_SPU;
  dma->delay_cycles = words * DMA_SPU_CYCLES_PER_WORD;
  if (dma->delay_cycles < DMA_SPU_MIN_DELAY) {
    dma->delay_cycles = DMA_SPU_MIN_DELAY;
  }
  dma->delay_words = words;
  dma->delay_bus_error = bus_error;
  dma->delay_active = true;
  machine->spu.transfer_busy = true;
}

static void dma_run_mdec(Machine* machine, bool to_device, u32 leftover = 0) {
  u32 channel = to_device ? DMA_CHANNEL_MDEC_IN : DMA_CHANNEL_MDEC_OUT;
  DmaChannel* ch = &machine->dma.channel[channel];
  u32 sync = (u32)ch->chcr_sync;
  u64 word_count = dma_block_words(ch);

  if (!to_device) {
    if (machine->mdec.decoding) {
      // The drain has not produced the requested bytes yet. Leave the
      // channel started and retry shortly instead of moving zeros.
      u64 available =
          machine->mdec.output_bytes > machine->mdec.output_read
              ? (u64)(machine->mdec.output_bytes - machine->mdec.output_read) /
                    DMA_WORD_BYTES
              : 0u;
      if (available < word_count) {
        machine->dma.mdec_wait_active = true;
        machine->dma.mdec_wait_cycles =
            leftover >= DMA_MDEC_RECHECK_CYCLES
                ? 0u
                : DMA_MDEC_RECHECK_CYCLES - leftover;
        dma_set_pending(&machine->dma, channel, false);
        return;
      }
    }
    // Only clear an in-flight MDEC-out wait when servicing MDEC-out; starting
    // an MDEC-in transfer must not strand a waiting channel 1.
    machine->dma.mdec_wait_active = false;
    machine->dma.mdec_wait_cycles = 0;
  }

  u32 addr = (ch->madr & DMA_ADDRESS_MASK) & ~DMA_WORD_ALIGN_MASK;
  u32 words = 0;
  bool bus_error = false;
  for (u64 i = 0; i < word_count; i++) {
    if (!dma_address_in_ram(machine, addr)) {
      bus_error = true;
      break;
    }
    if (to_device) {
      u32 word = dma_ram_read_word(machine, addr);
      mdec_write(&machine->mdec, 0, word);
    } else {
      u32 word = mdec_read(&machine->mdec, 0);
      dma_ram_write_word(machine, addr, word);
    }
    addr = dma_advance_address(addr, DMA_STEP_FORWARD);
    words++;
  }

  dma_complete_sync1(ch, sync == DMA_SYNC_REQUEST, addr, bus_error);
  dma_finish_channel(machine, channel, bus_error, words);
}

void dma_run_pending(Machine* machine) {
  DCHECK(machine);
  Dma* dma = &machine->dma;

  // Iterate only the requested channels. The common case is an empty mask, so
  // this is one load and a branch instead of a seven-channel loop.
  u32 pending = dma->pending_mask;
  if (pending == 0) [[likely]] {
    return;
  }
  while (pending != 0) {
    u32 channel = (u32)std::countr_zero(pending);
    pending &= pending - 1u;

    if (!dma_channel_enabled(dma, channel)) {
      continue;
    }

    switch (channel) {
    case DMA_CHANNEL_OTC:
      dma_run_otc(machine);
      break;
    case DMA_CHANNEL_GPU:
      dma_run_gpu(machine);
      break;
    case DMA_CHANNEL_CDROM:
      dma_run_cdrom(machine);
      break;
    case DMA_CHANNEL_SPU:
      dma_run_spu(machine);
      break;
    case DMA_CHANNEL_MDEC_IN:
      dma_run_mdec(machine, true);
      break;
    case DMA_CHANNEL_MDEC_OUT:
      dma_run_mdec(machine, false);
      break;
    }
  }
}

static u32 min_active_cycles(u32 best, bool active, u32 cycles) {
  return active && cycles < best ? cycles : best;
}

u32 dma_next_event_cycles(Dma const* dma) {
  DCHECK(dma);
  u32 next = DMA_NO_EVENT_CYCLES;
  next = min_active_cycles(next, dma->delay_active, dma->delay_cycles);
  next = min_active_cycles(next, dma->mdec_wait_active, dma->mdec_wait_cycles);
  next = min_active_cycles(next, dma->irq_pending, dma->irq_delay);
  return next;
}

void dma_tick(Machine* machine, u32 cycles) {
  DCHECK(machine);
  Dma* dma = &machine->dma;
  u32 remaining = cycles;

  // An SPU transfer keeps its channel busy for the transfer duration even
  // though the data has already moved.
  if (dma->delay_active) {
    if (dma->delay_cycles <= remaining) {
      u32 const elapsed = dma->delay_cycles;
      remaining -= elapsed;
      dma->delay_active = false;
      dma->delay_cycles = 0;
      if (dma->delay_channel == DMA_CHANNEL_SPU) {
        machine->spu.transfer_busy = false;
      }
      dma_finish_channel(machine, dma->delay_channel, dma->delay_bus_error,
                         dma->delay_words);
    } else {
      dma->delay_cycles -= remaining;
      remaining = 0;
    }
  }

  // A waiting MDEC-out transfer retries as decoded output appears.
  if (dma->mdec_wait_active) {
    if (dma->mdec_wait_cycles <= remaining) {
      remaining -= dma->mdec_wait_cycles;
      dma->mdec_wait_active = false;
      dma->mdec_wait_cycles = 0;
      dma_run_mdec(machine, false, remaining);
      if (dma->mdec_wait_active) {
        // The leftover cycles were folded into the re-armed wait, not the
        // pending IRQ deadline.
        remaining = 0;
      }
    } else {
      dma->mdec_wait_cycles -= remaining;
      remaining = 0;
    }
  }

  if (!dma->irq_pending) {
    return;
  }
  if (dma->irq_delay <= remaining) {
    dma->irq_pending = false;
    dma->irq_delay = 0;
    // DICR.bit31 is the level the CPU sees; if software acknowledged the
    // flags while the delay ran, there is no request left to deliver.
    if ((dma->interrupt & DMA_DICR_MASTER_FLAG) != 0) {
      interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_DMA);
    }
  } else {
    dma->irq_delay -= remaining;
  }
}
