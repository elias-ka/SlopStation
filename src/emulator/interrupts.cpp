#include "interrupts.h"

#include "cpu.h"

enum : u32 {
  INTERRUPTS_MASK_OFFSET = 0x4,
};

void interrupts_reset(Interrupts* interrupts) {
  DCHECK(interrupts);
  interrupts->status = 0;
  interrupts->mask = 0;
  interrupts->cpu_line = 0;
}

u32 interrupts_read(Interrupts* interrupts, u32 offset, u32 width) {
  DCHECK(interrupts);
  u32 value =
      offset < INTERRUPTS_MASK_OFFSET ? interrupts->status : interrupts->mask;
  u32 shift = (offset & 3u) * 8u;
  return (value >> shift) & width_mask(width);
}

void interrupts_write(Interrupts* interrupts, u32 offset, u32 value,
                      u32 width) {
  DCHECK(interrupts);
  (void)width;

  // On-die MMIO writes arrive shifted into the addressed byte lane. The
  // status and mask registers are 16-bit, so the low halfword holds the
  // written value for both the low and high byte accesses.
  // ps1_docs/system/interrupts.md
  u32 raw = value & 0xFFFFu;

  if (offset < INTERRUPTS_MASK_OFFSET) {
    // I_STAT is write-0-to-acknowledge: a zero bit clears its source and a
    // one bit leaves it unchanged.
    interrupts->status = (interrupts->status & raw) & INTERRUPTS_SOURCE_MASK;
  } else {
    interrupts->mask = raw & INTERRUPTS_SOURCE_MASK;
  }
}

void interrupts_raise(Interrupts* interrupts, u32 source) {
  DCHECK(interrupts);
  CHECK(source < INTERRUPTS_SOURCE_COUNT);
  interrupts->status =
      (interrupts->status | (1u << source)) & INTERRUPTS_SOURCE_MASK;
}

static u32 interrupt_line(Interrupts const* interrupts) {
  return (interrupts->status & interrupts->mask) != 0 ? CAUSE_IP2 : 0u;
}

void interrupts_update_cpu(Interrupts* interrupts, Cpu* cpu) {
  DCHECK(interrupts);
  DCHECK(cpu);

  // CAUSE.bit10 is the live hardware interrupt line, not a latch. It follows
  // (I_STAT & I_MASK) and must not disturb the software interrupt bits 8-9.
  // ps1_docs/system/interrupts.md
  //
  // The per-instruction reference path calls this every step, where an
  // unchanged line is the common case; the scheduled path calls it at
  // device-service boundaries. Both return without touching CAUSE when the
  // live line is unchanged.
  u32 line = interrupt_line(interrupts);
  if (interrupts->cpu_line == line) {
    return;
  }
  interrupts->cpu_line = line;
  u32 cause = cpu->cop0[COP0_CAUSE];
  cpu->cop0[COP0_CAUSE] = (cause & ~CAUSE_IP2) | line;
}
