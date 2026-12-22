#include "dma.h"

#include "machine.h"

#include "log.h"

#include <bit>

enum : u32 {
  DMA_CHCR_OTC_WRITABLE = 0x51000000u,
  DMA_CHCR_OTC_PAUSE = 1u << 30,
  DMA_CHCR_OTC_IDLE = 0x00000002u,
  DMA_DICR_WRITABLE = 0x00FF807Fu,
  DMA_GP0_ADDRESS = 0x1F801810u,
  DMA_GPU_WORD_BUDGET = 1u << 20,
  DMA_GPU_NODE_BUDGET = 1u << 20,
  DMA_CDROM_WORD_BUDGET = 1u << 20,
  DMA_SPU_WORD_BUDGET = 1u << 20,
  DMA_SPU_CYCLES_PER_WORD = 16,
  // Re-check interval while an MDEC-out transfer waits for decoded output.
  DMA_MDEC_RECHECK_CYCLES = 64,
};

static u32 channel_flag_bit(u32 channel) { return 1u << (24u + channel); }

static u32 channel_mask_bit(u32 channel) { return 1u << (16u + channel); }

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

static bool dma_channel_enabled(Dma const* dma, u32 channel) {
  DCHECK(dma);
  CHECK(channel < DMA_CHANNEL_COUNT);
  return (dma->control & (1u << (channel * 4u + 3u))) != 0;
}

u32 dma_read(Dma* dma, u32 offset, u32 width) {
  DCHECK(dma);
  u32 value = 0;

  if (offset < DMA_DPCR_OFFSET) {
    u32 channel = offset / DMA_CHANNEL_STRIDE;
    // CHCR at +8h is mirrored at +Ch. ps1_docs/system/memorymap.md,
    // ps1_docs/system/unpredictablethings.md (DMAx.CTRL/MIRR).
    u32 reg = offset & 0xCu;
    if (reg == 0xC) {
      reg = 0x8;
    }
    if (channel < DMA_CHANNEL_COUNT) {
      DmaChannel* ch = &dma->channel[channel];
      if (reg == 0x0) {
        value = ch->madr;
      } else if (reg == 0x4) {
        value = ch->bcr;
      } else if (reg == 0x8) {
        value = ch->chcr;
      }
    }
  } else if ((offset & ~3u) == DMA_DPCR_OFFSET) {
    value = dma->control;
  } else if ((offset & ~3u) == DMA_DICR_OFFSET) {
    value = dma->interrupt;
  }

  u32 shift = (offset & 3u) * 8u;
  return (value >> shift) & width_mask(width);
}

bool dma_write(Dma* dma, u32 offset, u32 value, u32 width) {
  DCHECK(dma);
  (void)width;

  if (offset < DMA_DPCR_OFFSET) {
    u32 channel = offset / DMA_CHANNEL_STRIDE;
    u32 reg = offset & 0xCu;
    if (reg == 0xC) {
      reg = 0x8;
    }
    if (channel >= DMA_CHANNEL_COUNT) {
      return false;
    }

    DmaChannel* ch = &dma->channel[channel];
    if (reg == 0x0) {
      ch->madr = value & 0x00FFFFFFu;
    } else if (reg == 0x4) {
      ch->bcr = value;
    } else if (reg == 0x8) {
      if (channel == DMA_CHANNEL_OTC) {
        ch->chcr = (value & DMA_CHCR_OTC_WRITABLE) | DMA_CHCR_OTC_IDLE;
        if ((ch->chcr & (DMA_CHCR_START | DMA_CHCR_FORCE)) ==
            (DMA_CHCR_START | DMA_CHCR_FORCE)) {
          dma->pending_mask |= 1u << channel;
        } else {
          dma->pending_mask &= ~(1u << channel);
        }
      } else {
        ch->chcr = value;
        if (channel == DMA_CHANNEL_GPU || channel == DMA_CHANNEL_CDROM ||
            channel == DMA_CHANNEL_SPU || channel == DMA_CHANNEL_MDEC_IN ||
            channel == DMA_CHANNEL_MDEC_OUT) {
          if (ch->chcr_start) {
            dma->pending_mask |= 1u << channel;
          } else {
            dma->pending_mask &= ~(1u << channel);
          }
        }
      }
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

bool dma_set_channel_flag(Dma* dma, u32 channel) {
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

bool dma_set_bus_error(Dma* dma, bool raised) {
  DCHECK(dma);
  u32 before = dma->interrupt;
  if (raised) {
    dma->interrupt |= DMA_DICR_BUS_ERROR;
  } else {
    dma->interrupt &= ~DMA_DICR_BUS_ERROR;
  }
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
    irq3 = dma_set_bus_error(dma, true) || irq3;
  }
  if (irq3 && !dma->irq_pending) {
    // ps1_docs/system/dmachannels.md: a GPU DMA takes about one cycle per
    // word plus fixed overhead. Keep the DICR flag immediate and defer the
    // CPU interrupt so it cannot preempt an exception handler's context
    // restore.
    u32 delay = words + 64u;
    if (delay < 256u) {
      delay = 256u;
    }
    dma->irq_delay = delay;
    dma->irq_pending = true;
  }
  dma->pending_mask &= ~(1u << channel);
}

static bool dma_address_in_ram(Machine* machine, u32 address) {
  return (address & 0x00FFFFFFu) < machine->bus.ram_mirror_size;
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
  code_cache_note_dma_ram_write(&machine->cache, &machine->bus, address);
}

static bool dma_gpu_write_word(Machine* machine, u32 word) {
  // A GP0 write cannot fault and needs no register decode. When neither trace
  // hook is attached, feed the word straight to the command decoder.
  if (machine->debug_trace == nullptr && machine->trace_dev == nullptr) {
    gpu_gp0_write(&machine->gpu, word);
    return true;
  }
  bus_write32(&machine->bus, DMA_GP0_ADDRESS, word);
  return !machine->bus.fault;
}

static void dma_run_gpu_list(Machine* machine, bool to_device) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_GPU];

  u32 addr = ch->madr & 0x00FFFFFFu;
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

    u32 next = header & 0x00FFFFFFu;
    u32 count = header >> 24;

    if (to_device) {
      for (u32 i = 0; i < count; i++) {
        if (++words > DMA_GPU_WORD_BUDGET) {
          bus_error = true;
          break;
        }
        addr = (addr + 4u) & 0x00FFFFFFu;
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
      addr = (addr + count * 4u) & 0x00FFFFFFu;
    }

    if (bus_error) {
      break;
    }
    if (next == 0x00FFFFFFu) {
      ch->madr = 0x00FFFFFFu;
      break;
    }
    addr = next;
  }

  dma_finish_channel(machine, DMA_CHANNEL_GPU, bus_error, words);
}

static void dma_run_gpu_block(Machine* machine, bool to_device,
                              bool update_madr, u64 word_count) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_GPU];

  u32 addr = ch->madr & 0x00FFFFFFu;
  u32 step = ch->chcr_step ? 0xFFFFFFFCu : 4u;
  u64 words = 0;
  bool bus_error = false;
  bool const batch_gpu = step == 4 && machine->debug_trace == nullptr &&
                         machine->trace_dev == nullptr;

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
      u64 const ram_run = (BUS_RAM_SIZE - ram_offset) / 4u;
      u64 const remaining = word_count - i;
      u64 const budget = DMA_GPU_WORD_BUDGET - words;
      u64 run = remaining;
      if (run > budget) {
        run = budget;
      }
      if (run > ram_run) {
        run = ram_run;
      }
      if (run > 4096u) {
        run = 4096u;
      }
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
      }
      words += run;
      i += run;
      addr = (addr + (u32)run * 4u) & 0x00FFFFFFu;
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
    addr = (addr + step) & 0x00FFFFFFu;
    i++;
  }

  if (update_madr && !bus_error) {
    // SyncMode 1 consumes the block count as it transfers.
    ch->madr = addr;
    ch->bcr &= 0xFFFFu;
  }
  dma_finish_channel(machine, DMA_CHANNEL_GPU, bus_error,
                     word_count > 0xFFFFFFFFull ? 0xFFFFFFFFu
                                                : (u32)word_count);
}

static void dma_run_gpu(Machine* machine) {
  DmaChannel* ch = &machine->dma.channel[DMA_CHANNEL_GPU];
  u32 sync = (u32)ch->chcr_sync;
  bool to_device = ch->chcr_direction != 0;

  if (sync == 2) {
    dma_run_gpu_list(machine, to_device);
    return;
  }

  if (sync == 3) {
    // The reserved mode locks up real hardware; complete it here instead
    // of stalling the interpreter indefinitely.
    dma_finish_channel(machine, DMA_CHANNEL_GPU, false, 0);
    return;
  }

  u32 blocks = (ch->bcr >> 16) & 0xFFFFu;
  u32 block_size = ch->bcr & 0xFFFFu;
  if (blocks == 0) {
    blocks = 0x10000;
  }
  if (block_size == 0) {
    block_size = 0x10000;
  }
  if (sync == 0) {
    // Burst mode uses BCR as a plain word count.
    block_size = ch->bcr & 0xFFFFu;
    if (block_size == 0) {
      block_size = 0x10000;
    }
    blocks = 1;
  }

  u64 word_count = (u64)blocks * (u64)block_size;
  dma_run_gpu_block(machine, to_device, sync == 1, word_count);
}

static void dma_run_otc(Machine* machine) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_OTC];

  u32 addr = ch->madr & 0x00FFFFFFu;
  u32 count = ch->bcr & 0xFFFFu;
  if (count == 0) {
    count = 0x10000;
  }

  bool bus_error = false;
  for (u32 i = 0; i < count; i++) {
    if (!dma_address_in_ram(machine, addr)) {
      bus_error = true;
      break;
    }
    u32 next = i + 1 == count ? 0x00FFFFFFu : (addr - 4u) & 0x00FFFFFFu;
    dma_ram_write_word(machine, addr, next);
    addr = (addr - 4u) & 0x00FFFFFFu;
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

  u64 word_count = 0;
  if (sync == 0) {
    u32 words = ch->bcr & 0xFFFFu;
    if (words == 0) {
      words = 0x10000;
    }
    word_count = words;
  } else {
    u32 blocks = (ch->bcr >> 16) & 0xFFFFu;
    u32 block_size = ch->bcr & 0xFFFFu;
    if (blocks == 0) {
      blocks = 0x10000;
    }
    if (block_size == 0) {
      block_size = 0x10000;
    }
    word_count = (u64)blocks * (u64)block_size;
  }

  if (!machine->cdrom.data_request && !dma->cdrom_underflow_reported) {
    LOG_WARNING(Dma, "CD-ROM DMA started with no prepared sector");
    dma->cdrom_underflow_reported = true;
  }

  u32 addr = ch->madr & 0x00FFFFFFu;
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

    addr = (addr + 4u) & 0x00FFFFFFu;
    words++;
  }
  // SyncMode 0 leaves MADR and BCR as written; SyncMode 1 walks them.
  if (sync == 1 && !bus_error) {
    ch->madr = addr;
    ch->bcr &= 0xFFFFu;
  }
  if (machine->cdrom.trace) {
    LOG_DEBUG(Cdrom, "dma {} words -> {:08x}", words, addr);
  }
  dma_finish_channel(machine, DMA_CHANNEL_CDROM, bus_error, words);
}

static void dma_run_spu(Machine* machine) {
  Dma* dma = &machine->dma;
  DmaChannel* ch = &dma->channel[DMA_CHANNEL_SPU];
  u32 sync = (u32)ch->chcr_sync;
  bool to_device = ch->chcr_direction != 0;

  u64 word_count = 0;
  if (sync == 0) {
    u32 words = ch->bcr & 0xFFFFu;
    if (words == 0) {
      words = 0x10000;
    }
    word_count = words;
  } else {
    u32 blocks = (ch->bcr >> 16) & 0xFFFFu;
    u32 block_size = ch->bcr & 0xFFFFu;
    if (blocks == 0) {
      blocks = 0x10000;
    }
    if (block_size == 0) {
      block_size = 0x10000;
    }
    word_count = (u64)blocks * (u64)block_size;
  }

  // Data only moves while the SPU's applied transfer mode matches the
  // direction; the channel still completes so software cannot hang.
  SpuTransferMode mode = spu_transfer_mode(&machine->spu);
  bool mode_ok = to_device ? mode == SpuTransferMode::DmaWrite
                           : mode == SpuTransferMode::DmaRead;

  u32 addr = ch->madr & 0x00FFFFFFu;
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

    if (mode_ok && (addr & 3u) == 0 && machine->debug_trace == nullptr &&
        machine->trace_dev == nullptr) {
      u64 run = word_count - i;
      u64 const budget = DMA_SPU_WORD_BUDGET - words;
      if (run > budget) {
        run = budget;
      }
      u32 const ram_offset = addr & (BUS_RAM_SIZE - 1u);
      u64 const ram_words = (BUS_RAM_SIZE - ram_offset) / 4u;
      if (run > ram_words) {
        run = ram_words;
      }
      u32 const addr24 = addr & 0x00FFFFFFu;
      u32 const mirror = machine->bus.ram_mirror_size;
      u64 const mirror_words =
          addr24 < mirror ? (u64)(mirror - addr24) / 4u : 0u;
      if (run > mirror_words) {
        run = mirror_words;
      }
      u64 const wrap_words = (0x01000000u - addr24) / 4u;
      if (run > wrap_words) {
        run = wrap_words;
      }
      if (run > 0) {
        if (to_device) {
          u32 const* src = (u32 const*)(machine->bus.ram + ram_offset);
          spu_transfer_write_words(&machine->spu, src, (u32)run);
        } else {
          u32* dst = (u32*)(machine->bus.ram + ram_offset);
          spu_transfer_read_words(&machine->spu, dst, (u32)run);
          for (u32 k = 0; k < (u32)run; k++) {
            code_cache_note_dma_ram_write(
                &machine->cache, &machine->bus,
                (addr + k * 4u) & 0x00FFFFFFu);
          }
        }
        addr = (addr + (u32)run * 4u) & 0x00FFFFFFu;
        words += (u32)run;
        i += run;
        continue;
      }
    }

    if (to_device) {
      u32 word = dma_ram_read_word(machine, addr);
      if (mode_ok) {
        spu_transfer_write_word(&machine->spu, word);
      }
    } else {
      u32 word = mode_ok ? spu_transfer_read_word(&machine->spu) : 0u;
      dma_ram_write_word(machine, addr, word);
    }

    addr = (addr + 4u) & 0x00FFFFFFu;
    words++;
    i++;
  }
  if (sync == 1 && !bus_error) {
    ch->madr = addr;
    ch->bcr &= 0xFFFFu;
  }

  dma->pending_mask &= ~(1u << DMA_CHANNEL_SPU);
  dma->delay_channel = DMA_CHANNEL_SPU;
  dma->delay_cycles = words * DMA_SPU_CYCLES_PER_WORD;
  if (dma->delay_cycles < 256u) {
    dma->delay_cycles = 256u;
  }
  dma->delay_words = words;
  dma->delay_bus_error = bus_error;
  dma->delay_active = true;
  machine->spu.transfer_busy = true;
}

static u64 dma_block_words(DmaChannel const* ch) {
  u32 sync = (u32)ch->chcr_sync;
  u32 blocks = (ch->bcr >> 16) & 0xFFFFu;
  u32 block_size = ch->bcr & 0xFFFFu;
  if (sync == 0) {
    block_size = ch->bcr & 0xFFFFu;
    if (block_size == 0) {
      block_size = 0x10000;
    }
    blocks = 1;
  } else {
    if (blocks == 0) {
      blocks = 0x10000;
    }
    if (block_size == 0) {
      block_size = 0x10000;
    }
  }
  return (u64)blocks * block_size;
}

static void dma_run_mdec(Machine* machine, bool to_device) {
  u32 channel = to_device ? DMA_CHANNEL_MDEC_IN : DMA_CHANNEL_MDEC_OUT;
  DmaChannel* ch = &machine->dma.channel[channel];
  u32 sync = (u32)ch->chcr_sync;
  u64 word_count = dma_block_words(ch);

  if (!to_device && machine->mdec.decoding) {
    // The drain has not produced the requested bytes yet. Leave the
    // channel started and retry shortly instead of moving zeros.
    u64 available =
        machine->mdec.output_bytes > machine->mdec.output_read
            ? (u64)(machine->mdec.output_bytes - machine->mdec.output_read) / 4u
            : 0u;
    if (available < word_count) {
      machine->dma.mdec_wait_active = true;
      machine->dma.mdec_wait_cycles = DMA_MDEC_RECHECK_CYCLES;
      return;
    }
  }

  u32 addr = ch->madr & 0x00FFFFFFu;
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
    addr = (addr + 4u) & 0x00FFFFFFu;
    words++;
  }

  if (sync == 1 && !bus_error) {
    ch->madr = addr;
    ch->bcr &= 0xFFFFu;
  }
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

    if (channel == DMA_CHANNEL_OTC) {
      dma_run_otc(machine);
    } else if (channel == DMA_CHANNEL_GPU) {
      dma_run_gpu(machine);
    } else if (channel == DMA_CHANNEL_CDROM) {
      dma_run_cdrom(machine);
    } else if (channel == DMA_CHANNEL_SPU) {
      dma_run_spu(machine);
    } else if (channel == DMA_CHANNEL_MDEC_IN) {
      dma_run_mdec(machine, true);
    } else if (channel == DMA_CHANNEL_MDEC_OUT) {
      dma_run_mdec(machine, false);
    } else {
      dma->pending_mask &= ~(1u << channel);
    }
  }
}

u32 dma_next_event_cycles(Dma const* dma) {
  DCHECK(dma);
  u32 next = 0xFFFFFFFFu;
  if (dma->delay_active && dma->delay_cycles < next) {
    next = dma->delay_cycles;
  }
  if (dma->mdec_wait_active && dma->mdec_wait_cycles < next) {
    next = dma->mdec_wait_cycles;
  }
  if (dma->irq_pending && dma->irq_delay < next) {
    next = dma->irq_delay;
  }
  return next;
}

void dma_tick(Machine* machine, u32 cycles) {
  DCHECK(machine);
  Dma* dma = &machine->dma;

  // An SPU transfer keeps its channel busy for the transfer duration even
  // though the data has already moved.
  if (dma->delay_active) {
    if (dma->delay_cycles <= cycles) {
      dma->delay_active = false;
      dma->delay_cycles = 0;
      if (dma->delay_channel == DMA_CHANNEL_SPU) {
        machine->spu.transfer_busy = false;
      }
      dma_finish_channel(machine, dma->delay_channel, dma->delay_bus_error,
                         dma->delay_words);
    } else {
      dma->delay_cycles -= cycles;
    }
  }

  // A waiting MDEC-out transfer retries as decoded output appears.
  if (dma->mdec_wait_active) {
    if (dma->mdec_wait_cycles <= cycles) {
      dma->mdec_wait_active = false;
      dma->mdec_wait_cycles = 0;
      dma_run_mdec(machine, false);
    } else {
      dma->mdec_wait_cycles -= cycles;
    }
  }

  if (!dma->irq_pending) {
    return;
  }
  if (dma->irq_delay <= cycles) {
    dma->irq_pending = false;
    dma->irq_delay = 0;
    // DICR.bit31 is the level the CPU sees; if software acknowledged the
    // flags while the delay ran, there is no request left to deliver.
    if ((dma->interrupt & DMA_DICR_MASTER_FLAG) != 0) {
      interrupts_raise(&machine->interrupts, INTERRUPTS_IRQ_DMA);
    }
  } else {
    dma->irq_delay -= cycles;
  }
}
