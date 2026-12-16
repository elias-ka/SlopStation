#pragma once

#include "base.h"
#include "bit_field.h"

// Three 16-bit root counters. ps1_docs/system/timers.md
enum : u32 {
  TIMERS_BASE = 0x1F801100,
  TIMERS_SIZE = 0x30,
  TIMERS_COUNT = 3,
  TIMERS_STRIDE = 0x10,
};

struct TimerChannel {
  u16 counter;
  // Stored mode bits 0-9; INTF/EQUF/OVFF (bits 10-12) are composed at read
  // time from the flag bools below. ps1_docs/system/timers.md, MODE.
  union {
    u16 mode;
    BitField<0, 1, u16> mode_sync_enable;
    BitField<1, 2, u16> mode_sync_mode;
    BitField<3, 1, u16> mode_target_reset;
    BitField<4, 1, u16> mode_irq_compare;
    BitField<5, 1, u16> mode_irq_overflow;
    BitField<6, 1, u16> mode_repeat;
    BitField<7, 1, u16> mode_toggle;
    BitField<8, 1, u16> mode_ext_clock;
    BitField<9, 1, u16> mode_prescaler;
  };
  u16 target;

  // Bit 10 of the mode register: toggle state for LEVL mode.
  bool intf;
  bool equf;
  bool ovff;
  bool one_shot_done;
  bool irq_line;
  bool pulse_restore; // pulse mode: INTF is low until the next step
  bool sync_started;  // GATM=3: the first hblank/vblank has occurred
  u32 sub_cycles;
  u32 ext_accumulator;
};

struct Timers {
  TimerChannel channel[TIMERS_COUNT];
};

void timers_reset(Timers* timers);

// Offset is relative to TIMERS_BASE.
u32 timers_read(Timers* timers, u32 offset, u32 width);
void timers_write(Timers* timers, u32 offset, u32 value, u32 width);

// Advances every counter and returns the current IRQ line mask (bits 0..2).
// `hblank_ticks` and `vblank_ticks` are the scanline and field events in this
// step; a pulse line is true for exactly one step and callers raise the
// interrupt on a zero-to-one transition.
u32 timers_step(Timers* timers, u32 cycles, u32 hblank_ticks, u32 vblank_ticks);

// Cycles until the earliest tick-driven timer event (compare, overflow, or
// pulse INTF restoration), relative to the current timer state. Returns
// 0xFFFFFFFFu when only GPU-synchronized events or stopped channels remain.
u32 timers_next_event_cycles(Timers const* timers);

// True when any timer needs scanline (hblank) or VBlank edges to advance its
// source or gating state; the scheduler then keeps the GPU on that cadence.
bool timers_needs_hblank(Timers const* timers);
bool timers_needs_vblank(Timers const* timers);
