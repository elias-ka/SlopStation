#include "timers.h"

// ps1_docs/system/timers.md
enum : u16 {
  // Stored mode bits live in the TimerChannel.mode view; these flag bits
  // are composed into the readback value only.
  TIMER_MODE_STORED_MASK = 0x03FF,
  TIMER_MODE_INTF = 1u << 10,
  TIMER_EQUF = 1u << 11,
  TIMER_OVFF = 1u << 12,
  TIMER_COUNTER_MAX = 0xFFFF,
};

enum : u32 {
  TIMER_REG_COUNTER = 0,
  TIMER_REG_MODE = 4,
  TIMER_REG_TARGET = 8,
  TIMER_MODE_BYTES = 2,
  TIMER_MODE_END = TIMER_REG_MODE + TIMER_MODE_BYTES,
  TIMER_CHANNEL_0 = 0,
  TIMER_CHANNEL_1 = 1,
  TIMER_CHANNEL_2 = 2,
  // GATM values. Timer 2 treats pause and start-on-event as stopped forever.
  TIMER_GATM_PAUSE = 0,
  TIMER_GATM_RESET = 1,
  TIMER_GATM_RESET_AND_PAUSE = 2,
  TIMER_GATM_START_ON_EVENT = 3,
  TIMER_PRESCALER_DIVISOR = 8,
  TIMER_DOTCLOCK_NUM = 11,
  TIMER_DOTCLOCK_DEN = 7,
  TIMER_COUNTER_WRAP = 0x10000,
  TIMER_NO_EVENT_CYCLES = 0xFFFFFFFFu,
};

static TimerChannel* channel_for(Timers* timers, u32 offset, u32* reg) {
  if (offset >= TIMERS_SIZE) {
    return nullptr;
  }
  u32 index = offset / TIMERS_STRIDE;
  DCHECK(index < TIMERS_COUNT);
  *reg = offset % TIMERS_STRIDE;
  return &timers->channel[index];
}

static u16 mode_value(TimerChannel const* channel) {
  return (u16)((channel->mode & TIMER_MODE_STORED_MASK) |
               (channel->intf ? TIMER_MODE_INTF : 0) |
               (channel->equf ? TIMER_EQUF : 0) |
               (channel->ovff ? TIMER_OVFF : 0));
}

static void clear_mode_flags(TimerChannel* channel) {
  channel->equf = false;
  channel->ovff = false;
}

static void put_u16_le(u8* dst, u16 value) {
  dst[0] = (u8)(value & 0xFFu);
  dst[1] = (u8)(value >> 8);
}

static void write_mode(TimerChannel* channel, u16 value) {
  channel->mode = (u16)(value & TIMER_MODE_STORED_MASK);
  // A mode write sets INTF, the no-request state. ps1_docs/system/timers.md
  channel->intf = true;
  channel->counter = 0;
  clear_mode_flags(channel);
  channel->one_shot_done = false;
  channel->irq_line = false;
  channel->pulse_restore = false;
  channel->sync_started = false;
  channel->sub_cycles = 0;
  channel->ext_accumulator = 0;
}

static void write_register(TimerChannel* channel, u32 reg, u16 value) {
  switch (reg) {
  case TIMER_REG_COUNTER:
    channel->counter = value;
    break;
  case TIMER_REG_MODE:
    write_mode(channel, value);
    break;
  case TIMER_REG_TARGET:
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
    case TIMER_REG_COUNTER:
      return channel->counter;
    case TIMER_REG_MODE: {
      u16 mode = mode_value(channel);
      // Reading the mode register clears the compare/overflow flags.
      clear_mode_flags(channel);
      return mode;
    }
    case TIMER_REG_TARGET:
      return channel->target;
    default:
      break;
    }
  }

  u8 block[TIMERS_STRIDE] = {};
  put_u16_le(&block[TIMER_REG_COUNTER], channel->counter);
  put_u16_le(&block[TIMER_REG_MODE], mode_value(channel));
  put_u16_le(&block[TIMER_REG_TARGET], channel->target);

  u32 value = 0;
  for (u32 i = 0; i < width && reg + i < TIMERS_STRIDE; i++) {
    value |= (u32)block[reg + i] << (i * 8u);
  }

  // Reading the mode register clears the compare/overflow flags.
  if (reg < TIMER_MODE_END && reg + width > TIMER_REG_MODE) {
    clear_mode_flags(channel);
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
  bool overflow = channel->counter == TIMER_COUNTER_MAX;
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

static u32 timer_source_ticks(TimerChannel* channel, u32 channel_index,
                              u32 cycles, u32 hblank_ticks) {
  if (channel_index != TIMER_CHANNEL_2 && channel->mode_ext_clock != 0) {
    if (channel_index == TIMER_CHANNEL_0) {
      // Timer0 dotclock: 53.2224 MHz / 33.8688 MHz ~= 11/7.
      channel->ext_accumulator += cycles * TIMER_DOTCLOCK_NUM;
      u32 const ticks = channel->ext_accumulator / TIMER_DOTCLOCK_DEN;
      channel->ext_accumulator %= TIMER_DOTCLOCK_DEN;
      return ticks;
    }
    // Timer1 hblank: one tick per scanline event.
    return hblank_ticks;
  }
  if (channel_index == TIMER_CHANNEL_2 && channel->mode_prescaler != 0) {
    channel->sub_cycles += cycles;
    u32 const ticks = channel->sub_cycles / TIMER_PRESCALER_DIVISOR;
    channel->sub_cycles %= TIMER_PRESCALER_DIVISOR;
    return ticks;
  }
  return cycles;
}

static u32 timer_sync_events(u32 channel_index, u32 hblank_ticks,
                             u32 vblank_ticks) {
  if (channel_index == TIMER_CHANNEL_0) {
    return hblank_ticks;
  }
  if (channel_index == TIMER_CHANNEL_1) {
    return vblank_ticks;
  }
  return 0;
}

static u32 timer_target_distance(TimerChannel const* channel) {
  return (u32)((channel->target - channel->counter) & TIMER_COUNTER_MAX);
}

static u32 timer_ticks_to_compare(TimerChannel const* channel) {
  u32 const distance = timer_target_distance(channel);
  return distance != 0 ? distance : TIMER_COUNTER_WRAP;
}

static u32 timer_overflow_distance(TimerChannel const* channel) {
  return (u32)((TIMER_COUNTER_MAX - channel->counter) & TIMER_COUNTER_MAX);
}

static bool timer_waits_for_first_sync(TimerChannel const* channel) {
  return channel->mode_sync_enable != 0 &&
         (u32)channel->mode_sync_mode == TIMER_GATM_START_ON_EVENT &&
         !channel->sync_started;
}

static bool timer_resets_on_sync_event(TimerChannel const* channel) {
  return channel->mode_sync_enable != 0 &&
         (u32)channel->mode_sync_mode == TIMER_GATM_RESET;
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

    u32 ticks = timer_source_ticks(channel, i, cycles, hblank_ticks);

    // GATF/GATM synchronization. ps1_docs/system/timers.md
    bool gated = channel->mode_sync_enable != 0;
    u32 gatm = (u32)channel->mode_sync_mode;
    u32 sync_events = timer_sync_events(i, hblank_ticks, vblank_ticks);
    if (gated) {
      if (i == TIMER_CHANNEL_2) {
        // 0/3 stop the counter at its current value; 1/2 free-run.
        if (gatm == TIMER_GATM_PAUSE || gatm == TIMER_GATM_START_ON_EVENT) {
          ticks = 0;
        }
      } else if (gatm == TIMER_GATM_START_ON_EVENT && !channel->sync_started) {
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
    u32 distance_to_target = timer_target_distance(channel);
    bool compare_in_window =
        distance_to_target != 0 && distance_to_target <= ticks;
    bool overflow_in_window =
        (u32)channel->counter + ticks >= TIMER_COUNTER_MAX;
    if (ticks < TIMER_COUNTER_WRAP && !compare_in_window && !overflow_in_window)
        [[likely]] {
      channel->counter = (u16)(channel->counter + ticks);
    } else {
      u32 remaining = ticks;
      while (remaining > 0) {
        u32 to_compare = timer_ticks_to_compare(channel);
        u32 to_overflow = timer_overflow_distance(channel);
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
    if (gated && (i == TIMER_CHANNEL_0 || i == TIMER_CHANNEL_1) &&
        gatm == TIMER_GATM_RESET && sync_events != 0) {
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
  u32 best = TIMER_NO_EVENT_CYCLES;
  for (u32 i = 0; i < TIMERS_COUNT; i++) {
    TimerChannel const* channel = &timers->channel[i];
    bool const gated = channel->mode_sync_enable != 0;
    u32 const gatm = (u32)channel->mode_sync_mode;

    if (channel->pulse_restore && best > 1u) {
      best = 1u;
    }
    if (gated) {
      if (i == TIMER_CHANNEL_2 &&
          (gatm == TIMER_GATM_PAUSE || gatm == TIMER_GATM_START_ON_EVENT)) {
        continue; // stopped until the mode is rewritten
      }
      if (timer_waits_for_first_sync(channel)) {
        continue; // waits for the first hblank/VBlank event (GPU-synced)
      }
    }
    if (i == TIMER_CHANNEL_1 && channel->mode_ext_clock != 0) {
      continue; // Timer1 hblank source ticks only on GPU scanline events
    }

    // Next tick that can set compare or overflow flags. Keep the same
    // distance rules as timers_step: a target equal to the counter does not
    // match until a full 16-bit wrap, and overflow occurs on reaching FFFFh.
    u32 to_compare = timer_ticks_to_compare(channel);
    u32 overflow_distance = timer_overflow_distance(channel);
    u32 to_overflow =
        overflow_distance == 0 ? (u32)TIMER_COUNTER_WRAP : overflow_distance;
    u32 ticks = to_compare < to_overflow ? to_compare : to_overflow;

    u64 cycles = ticks;
    if (i == TIMER_CHANNEL_2 && channel->mode_prescaler != 0) {
      u64 need = (u64)ticks * TIMER_PRESCALER_DIVISOR;
      u64 have = channel->sub_cycles;
      cycles = need > have ? need - have : 0;
    } else if (i == TIMER_CHANNEL_0 && channel->mode_ext_clock != 0) {
      // Dotclock: ext_accumulator gains 11 per CPU cycle and ticks every 7.
      u64 need = (u64)ticks * TIMER_DOTCLOCK_DEN;
      u64 have = channel->ext_accumulator;
      cycles = need > have ? (need - have + (TIMER_DOTCLOCK_NUM - 1u)) /
                                 TIMER_DOTCLOCK_NUM
                           : 0;
    }
    if (cycles > TIMER_NO_EVENT_CYCLES) {
      cycles = TIMER_NO_EVENT_CYCLES;
    }
    if ((u32)cycles < best) {
      best = (u32)cycles;
    }
  }
  return best;
}

bool timers_needs_hblank(Timers const* timers) {
  DCHECK(timers);
  TimerChannel const* timer0 = &timers->channel[TIMER_CHANNEL_0];
  if (timer_resets_on_sync_event(timer0) ||
      timer_waits_for_first_sync(timer0)) {
    return true;
  }
  TimerChannel const* timer1 = &timers->channel[TIMER_CHANNEL_1];
  return timer1->mode_ext_clock != 0;
}

bool timers_needs_vblank(Timers const* timers) {
  DCHECK(timers);
  TimerChannel const* timer1 = &timers->channel[TIMER_CHANNEL_1];
  return timer_resets_on_sync_event(timer1) ||
         timer_waits_for_first_sync(timer1);
}
