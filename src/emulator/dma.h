#pragma once

#include "base.h"
#include "bit_field.h"

struct Machine;

enum : u32 {
  DMA_BASE = 0x1F801080,
  DMA_SIZE = 0x80,
  DMA_CHANNEL_COUNT = 7,
  DMA_CHANNEL_STRIDE = 0x10,
  DMA_DPCR_OFFSET = 0x70,
  DMA_DICR_OFFSET = 0x74,
  DMA_DPCR_RESET = 0x07654321,
  DMA_CHANNEL_GPU = 2,
  DMA_CHANNEL_CDROM = 3,
  DMA_CHANNEL_SPU = 4,
  DMA_CHANNEL_OTC = 6,
  DMA_CHANNEL_MDEC_IN = 0,
  DMA_CHANNEL_MDEC_OUT = 1,
  DMA_CHCR_START = 1u << 24,
  DMA_CHCR_FORCE = 1u << 28,
  DMA_DICR_BUS_ERROR = 1u << 15,
  DMA_DICR_MASTER_ENABLE = 1u << 23,
  DMA_DICR_CHANNEL_FLAGS = 0x7F000000u,
  DMA_DICR_MASTER_FLAG = 1u << 31,
};

struct DmaChannel {
  u32 madr;
  u32 bcr;
  // Channel control register. ps1_docs/system/dmachannels.md
  union {
    u32 chcr;
    BitField<0, 1, u32> chcr_direction;
    BitField<1, 1, u32> chcr_step;
    BitField<9, 2, u32> chcr_sync;
    BitField<24, 1, u32> chcr_start;
    BitField<28, 1, u32> chcr_force;
  };
};

struct Dma {
  DmaChannel channel[DMA_CHANNEL_COUNT];
  u32 control;
  u32 interrupt;
  u32 pending_mask;

  // Completion interrupt is delivered after the transfer's emulated
  // duration so it cannot preempt an exception handler's context restore.
  u32 irq_delay;
  bool irq_pending;
  bool cdrom_underflow_reported;

  // SPU transfers move their data eagerly but keep the channel busy for the
  // transfer duration, so software can observe a transfer in progress.
  u32 delay_channel;
  u32 delay_cycles;
  u32 delay_words;
  bool delay_bus_error;
  bool delay_active;

  // MDEC-out waits for decoded output rather than transferring zeros; the
  // channel stays started and is retried on this short timer.
  bool mdec_wait_active;
  u32 mdec_wait_cycles;
};

void dma_reset(Dma* dma);
u32 dma_read(Dma* dma, u32 offset, u32 width);
bool dma_write(Dma* dma, u32 offset, u32 value, u32 width);
void dma_run_pending(Machine* machine);

// Advances the deferred completion interrupt by one CPU step.
void dma_tick(Machine* machine, u32 cycles);

// Cycles until the next busy-transfer or delayed-IRQ event. 0xFFFFFFFF means
// no event is pending.
u32 dma_next_event_cycles(Dma const* dma);
