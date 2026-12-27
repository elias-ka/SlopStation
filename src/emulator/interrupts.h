#pragma once

#include "base.h"

struct Cpu;

enum : u32 {
  INTERRUPTS_BASE = 0x1F801070,
  INTERRUPTS_SIZE = 0x8,
  INTERRUPTS_MASK_OFFSET = 0x4,
  INTERRUPTS_SOURCE_COUNT = 11,
  INTERRUPTS_SOURCE_MASK = (1u << INTERRUPTS_SOURCE_COUNT) - 1u,
  INTERRUPTS_IRQ_VBLANK = 0,
  INTERRUPTS_IRQ_GPU = 1,
  INTERRUPTS_IRQ_CDROM = 2,
  INTERRUPTS_IRQ_DMA = 3,
  INTERRUPTS_IRQ_TIMER0 = 4,
  INTERRUPTS_IRQ_TIMER1 = 5,
  INTERRUPTS_IRQ_TIMER2 = 6,
  INTERRUPTS_IRQ_CONTROLLER = 7,
  INTERRUPTS_IRQ_SIO = 8,
  INTERRUPTS_IRQ_SPU = 9,
};

struct Interrupts {
  u32 status;
  u32 mask;
  u32 cpu_line; // CAUSE.IP2 as last written, to skip unchanged updates
};

void interrupts_reset(Interrupts* interrupts);
u32 interrupts_read(Interrupts* interrupts, u32 offset, u32 width);
void interrupts_write(Interrupts* interrupts, u32 offset, u32 value, u32 width);
void interrupts_raise(Interrupts* interrupts, u32 source);
void interrupts_update_cpu(Interrupts* interrupts, Cpu* cpu);
