#include "timers.h"

// ps1_docs/system/timers.md
enum : u16 {
  // Stored mode bits live in the TimerChannel.mode view; these flag bits
  // are composed into the readback value only.
  TIMER_MODE_INTF = 1u << 10,
  TIMER_EQUF = 1u << 11,
  TIMER_OVFF = 1u << 12,
};

static TimerChannel* channel_for(Timers* timers, u32 offset, u32* reg) {
  if (offset >= TIMERS_SIZE) {
    return nullptr;
  }
  u32 index = offset / TIMERS_STRIDE;
  if (index >= TIMERS_COUNT) {
    return nullptr;
  }
  *reg = offset % TIMERS_STRIDE;
  return &timers->channel[index];
}

static u16 mode_value(TimerChannel const* channel) {
  return (u16)((channel->mode & 0x3FF) | (channel->intf ? TIMER_MODE_INTF : 0) |
               (channel->equf ? TIMER_EQUF : 0) |
               (channel->ovff ? TIMER_OVFF : 0));
}

static void write_mode(TimerChannel* channel, u16 value) {
  channel->mode = (u16)(value & 0x3FF);
  // A mode write sets INTF, the no-request state. ps1_docs/system/timers.md
  channel->intf = true;
  channel->counter = 0;
  channel->equf = false;
  channel->ovff = false;
  channel->one_shot_done = false;
  channel->irq_line = false;
  channel->pulse_restore = false;
  channel->sync_started = false;
  channel->sub_cycles = 0;
  channel->ext_accumulator = 0;
}

static void write_register(TimerChannel* channel, u32 reg, u16 value) {
  switch (reg) {
  case 0:
    channel->counter = value;
    break;
  case 4:
    write_mode(channel, value);
    break;
  case 8:
    channel->target = value;
    break;
  default:
    break;
  }
}

void timers_reset(Timers* timers) {
  DCHECK(timers);
  mem_zero(timers, (iz)sizeof(*timers));
}

u32 timers_read(Timers* timers, u32 offset, u32 width) {
  u32 reg = 0;
  TimerChannel* channel = channel_for(timers, offset, &reg);
  if (!channel || width == 0) {
    return 0;
  }
  if (width > 4) {
    width = 4;
  }

  // The common 16-bit register read needs no block assembly.
  if (width == 2) {
    switch (reg) {
    case 0:
      return channel->counter;
    case 4: {
      u16 mode = mode_value(channel);
      // Reading the mode register clears the compare/overflow flags.
      channel->equf = false;
      channel->ovff = false;
      return mode;
    }
    case 8:
      return channel->target;
    default:
      break;
    }
  }

  u8 block[TIMERS_STRIDE] = {};
  u16 count = channel->counter;
  u16 mode = mode_value(channel);
  u16 target = channel->target;
  block[0] = (u8)(count & 0xFF);
  block[1] = (u8)(count >> 8);
  block[4] = (u8)(mode & 0xFF);
  block[5] = (u8)(mode >> 8);
  block[8] = (u8)(target & 0xFF);
  block[9] = (u8)(target >> 8);

  u32 value = 0;
  for (u32 i = 0; i < width && reg + i < TIMERS_STRIDE; i++) {
    value |= (u32)block[reg + i] << (i * 8);
  }

  // Reading the mode register clears the compare/overflow flags.
  if (reg < 6 && reg + width > 4) {
    channel->equf = false;
    channel->ovff = false;
  }
  return value;
}

void timers_write(Timers* timers, u32 offset, u32 value, u32 width) {
  (void)width;

  // On-die stores latch the full bus word at the addressed word; the 16-bit
  // register lives in bits 0-15 of that word.
  // ps1_docs/system/partialwordwrites.md
  u32 word = offset & ~3u;
  u32 reg = 0;
  TimerChannel* channel = channel_for(timers, word, &reg);
  if (!channel) {
    return;
  }
  write_register(channel, reg, (u16)value);
}

static void timer_irq(TimerChannel* channel) {
  if (channel->mode_repeat == 0) {
    if (channel->one_shot_done) {
      return;
    }
    channel->one_shot_done = true;
  }

  if (channel->mode_toggle != 0) {
    channel->intf = !channel->intf;
    if (!channel->intf) {
      channel->irq_line = true;
    }
  } else {
    // Pulse mode reads INTF=1 except while the request is signalled;
    // the flag returns at the next step.
    channel->intf = false;
    channel->pulse_restore = true;
    channel->irq_line = true;
  }
}

static void timer_tick(TimerChannel* channel) {
  channel->counter = (u16)(channel->counter + 1);

  bool compare = channel->counter == channel->target;
  bool overflow = channel->counter == 0xFFFF;
  if (compare) {
    channel->equf = true;
  }
  if (overflow) {
    channel->ovff = true;
  }

  bool request = (compare && channel->mode_irq_compare != 0) ||
                 (overflow && channel->mode_irq_overflow != 0);
  if (request) {
    timer_irq(channel);
  }

  if ((compare && channel->mode_target_reset != 0) || overflow) {
    channel->counter = 0;
  }
}

u32 timers_step(Timers* timers, u32 cycles, u32 hblank_ticks,
                u32 vblank_ticks) {
  DCHECK(timers);
  u32 mask = 0;
  for (u32 i = 0; i < TIMERS_COUNT; i++) {
    TimerChannel* channel = &timers->channel[i];
    channel->irq_line = false;
    if (channel->pulse_restore) {
      channel->intf = true;
      channel->pulse_restore = false;
    }

    u32 ticks = 0;
    if (i != 2 && channel->mode_ext_clock != 0) {
      if (i == 0) {
        // Timer0 dotclock: 53.2224 MHz / 33.8688 MHz ~= 11/7.
        channel->ext_accumulator += cycles * 11;
        ticks = channel->ext_accumulator / 7;
        channel->ext_accumulator %= 7;
      } else {
        // Timer1 hblank: one tick per scanline event.
        ticks = hblank_ticks;
      }
    } else if (i == 2 && channel->mode_prescaler != 0) {
      channel->sub_cycles += cycles;
      ticks = channel->sub_cycles / 8;
      channel->sub_cycles %= 8;
    } else {
      ticks = cycles;
    }

    // GATF/GATM synchronization. ps1_docs/system/timers.md
    bool gated = channel->mode_sync_enable != 0;
    u32 gatm = (u32)channel->mode_sync_mode;
    u32 sync_events = i == 0 ? hblank_ticks : (i == 1 ? vblank_ticks : 0u);
    if (gated) {
      if (i == 2) {
        // 0/3 stop the counter at its current value; 1/2 free-run.
        if (gatm == 0 || gatm == 3) {
          ticks = 0;
        }
      } else if (gatm == 3 && !channel->sync_started) {
        // Pause until the first event, then free-run.
        if (sync_events != 0) {
          channel->sync_started = true;
        } else {
          ticks = 0;
        }
      }
    }

    // A channel only needs per-tick work when a compare or overflow event
    // can land inside this window. Otherwise the counter advances by the
    // whole tick count in one step, which leaves the counter, flags, and
    // interrupt line in exactly the state the walk would produce. When an
    // event is in the window, jump straight to the tick before it and let
    // the normal tick handler produce the event, so a repeating timer does
    // not walk every free-running cycle.
    // ps1_docs/system/timers.md
    u32 distance_to_target =
        (u32)((channel->target - channel->counter) & 0xFFFF);
    bool compare_in_window =
        distance_to_target != 0 && distance_to_target <= ticks;
    bool overflow_in_window = (u32)channel->counter + ticks >= 0xFFFF;
    if (ticks < 0x10000 && !compare_in_window && !overflow_in_window)
        [[likely]] {
      channel->counter = (u16)(channel->counter + ticks);
    } else {
      u32 remaining = ticks;
      while (remaining > 0) {
        u32 distance = (u32)((channel->target - channel->counter) & 0xFFFF);
        u32 to_compare = distance != 0 ? distance : 0x10000u;
        u32 to_overflow = 0xFFFFu - (u32)channel->counter;
        u32 to_event = to_compare < to_overflow ? to_compare : to_overflow;
        if (to_event > remaining) {
          channel->counter = (u16)(channel->counter + remaining);
          break;
        }
        u32 advance = to_event > 0 ? to_event - 1 : 0;
        channel->counter = (u16)(channel->counter + advance);
        remaining -= advance;
        timer_tick(channel);
        remaining--;
      }
    }
    if (gated && (i == 0 || i == 1) && gatm == 1 && sync_events != 0) {
      channel->counter = 0;
    }
    if (channel->irq_line) {
      mask |= 1u << i;
    }
  }
  return mask;
}

u32 timers_next_event_cycles(Timers const* timers) {
  DCHECK(timers);
  u32 best = 0xFFFFFFFFu;
  for (u32 i = 0; i < TIMERS_COUNT; i++) {
    TimerChannel const* channel = &timers->channel[i];
    bool const gated = channel->mode_sync_enable != 0;
    u32 const gatm = (u32)channel->mode_sync_mode;

    if (channel->pulse_restore && best > 1u) {
      best = 1u;
    }
    if (gated) {
      if (i == 2 && (gatm == 0 || gatm == 3)) {
        continue; // stopped until the mode is rewritten
      }
      if ((i == 0 || i == 1) && gatm == 3 && !channel->sync_started) {
        continue; // waits for the first hblank/VBlank event (GPU-synced)
      }
    }
    if (i == 1 && channel->mode_ext_clock != 0) {
      continue; // Timer1 hblank source ticks only on GPU scanline events
    }

    // Next tick that can set compare or overflow flags. Keep the same
    // distance rules as timers_step: a target equal to the counter does not
    // match until a full 16-bit wrap, and overflow occurs on reaching FFFFh.
    u32 to_compare = (u32)((channel->target - channel->counter) & 0xFFFFu);
    if (to_compare == 0) {
      to_compare = 0x10000u;
    }
    u32 overflow_distance = (u32)((0xFFFFu - channel->counter) & 0xFFFFu);
    u32 to_overflow = overflow_distance == 0 ? 0x10000u : overflow_distance;
    u32 ticks = to_compare < to_overflow ? to_compare : to_overflow;

    u64 cycles = ticks;
    if (i == 2 && channel->mode_prescaler != 0) {
      u64 need = (u64)ticks * 8u;
      u64 have = channel->sub_cycles;
      cycles = need > have ? need - have : 0;
    } else if (i == 0 && channel->mode_ext_clock != 0) {
      // Dotclock: ext_accumulator gains 11 per CPU cycle and ticks every 7.
      u64 need = (u64)ticks * 7u;
      u64 have = channel->ext_accumulator;
      cycles = need > have ? (need - have + 10u) / 11u : 0;
    }
    if (cycles > 0xFFFFFFFFu) {
      cycles = 0xFFFFFFFFu;
    }
    if ((u32)cycles < best) {
      best = (u32)cycles;
    }
  }
  return best;
}

bool timers_needs_hblank(Timers const* timers) {
  DCHECK(timers);
  TimerChannel const* timer0 = &timers->channel[0];
  if (timer0->mode_sync_enable != 0) {
    u32 const gatm = (u32)timer0->mode_sync_mode;
    if (gatm == 1 || (gatm == 3 && !timer0->sync_started)) {
      return true;
    }
  }
  TimerChannel const* timer1 = &timers->channel[1];
  return timer1->mode_ext_clock != 0;
}

bool timers_needs_vblank(Timers const* timers) {
  DCHECK(timers);
  TimerChannel const* timer1 = &timers->channel[1];
  if (timer1->mode_sync_enable == 0) {
    return false;
  }
  u32 const gatm = (u32)timer1->mode_sync_mode;
  return gatm == 1 || (gatm == 3 && !timer1->sync_started);
}
