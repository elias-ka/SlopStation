#include "base.h"
#include "machine.h"
#include "test_support.h"

#include <cstdio>

void test_timer_deadlines() {
  Timers timers{};
  timers_reset(&timers);

  // Park every channel on a path with no tick deadline: Timer0 waiting for
  // the first hblank, Timer1 on the hblank source, Timer2 gated stopped.
  timers.channel[0].mode = 7;      // GATF=1, GATM=3, not started
  timers.channel[1].mode = 1 << 8; // EXTC hblank source
  timers.channel[2].mode = 1;      // GATF=1, GATM=0
  check(timers_next_event_cycles(&timers) == 0xFFFFFFFFu,
        "no timer deadline when GPU/stopped channels remain");
  timers.channel[1].pulse_restore = true;
  check(timers_next_event_cycles(&timers) == 1,
        "pulse restore schedules the next cycle");
  timers.channel[1].pulse_restore = false;

  // System-clock compare.
  timers_reset(&timers);
  timers.channel[0].mode = 0;
  timers.channel[0].counter = 0;
  timers.channel[0].target = 100;
  check(timers_next_event_cycles(&timers) == 100,
        "system clock compare deadline");
  timers.channel[0].counter = 50;
  timers.channel[0].target = 50;
  check(timers_next_event_cycles(&timers) == 65485,
        "target equal to counter waits for overflow first");
  timers.channel[0].counter = 0xFF00;
  timers.channel[0].target = 0;
  check(timers_next_event_cycles(&timers) == 255,
        "overflow deadline from near the top");

  // Timer2 prescaler with a partial remainder.
  timers_reset(&timers);
  timers.channel[0].mode = 7;
  timers.channel[1].mode = 1 << 8;
  timers.channel[2].mode = 1 << 9; // PSCL
  timers.channel[2].counter = 0;
  timers.channel[2].target = 100;
  timers.channel[2].sub_cycles = 3;
  check(timers_next_event_cycles(&timers) == 797,
        "prescaler deadline accounts for sub-cycle remainder");

  // Timer0 dotclock source with a partial accumulator.
  timers_reset(&timers);
  timers.channel[0].mode = 1 << 8; // EXTC dotclock
  timers.channel[0].counter = 0;
  timers.channel[0].target = 10;
  timers.channel[0].ext_accumulator = 5;
  timers.channel[1].mode = 1 << 8;
  timers.channel[2].mode = 1;
  check(timers_next_event_cycles(&timers) == 6,
        "dotclock deadline accounts for accumulator remainder");

  timers_reset(&timers);
  check(!timers_needs_hblank(&timers) && !timers_needs_vblank(&timers),
        "default timers need no GPU events");
  timers.channel[0].mode = 3; // GATF=1, GATM=1
  check(timers_needs_hblank(&timers) && !timers_needs_vblank(&timers),
        "Timer0 hblank gating needs scanline edges");
  timers_reset(&timers);
  timers.channel[1].mode = 3; // GATF=1, GATM=1
  check(!timers_needs_hblank(&timers) && timers_needs_vblank(&timers),
        "Timer1 vblank gating needs VBlank edges");
  timers_reset(&timers);
  timers.channel[1].mode = 1 << 8;
  check(timers_needs_hblank(&timers) && !timers_needs_vblank(&timers),
        "Timer1 hblank source needs scanline edges");
}

void test_gpu_deadlines() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Gpu* gpu = &machine->gpu;

  check(gpu_next_scanline_cycles(gpu) == gpu_lines_to_cycles(1),
        "gpu next scanline from a clean line");
  machine->gpu.line_accumulator = GPU_NTSC_LINE_HALF_CYCLES - 1;
  check(gpu_next_scanline_cycles(gpu) == 1, "gpu next scanline at line end");

  // Reset GPU: scanline 0, default Y1=0x10/Y2=0x100 in a 263-line field.
  gpu_reset(gpu);
  u64 const vblank_cycles = gpu_lines_to_cycles(0x100);
  u64 const field_cycles = gpu_lines_to_cycles(GPU_NTSC_FIELD_LINES);
  check(gpu_next_deadline_cycles(gpu, true) == gpu_lines_to_cycles(1),
        "hblank consumer keeps the next scanline deadline");
  check(gpu_next_deadline_cycles(gpu, false) == (u32)vblank_cycles,
        "coalesced GPU deadline lands on the next VBlank start");

  // A field with no VBlank transition falls back to the field boundary.
  gpu_reset(gpu);
  gpu->display_v_start = 0;
  gpu->display_v_end = 0;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)field_cycles,
        "GPU deadline falls back to the field boundary without VBlank");

  // Wrapped display ranges place VBlank inside Y2..Y1; its rising edge is Y2.
  gpu_reset(gpu);
  gpu->display_v_start = 0x100;
  gpu->display_v_end = 0x10;
  u64 const wrapped_edge_cycles = gpu_lines_to_cycles(0x10);
  check(gpu_next_deadline_cycles(gpu, false) == (u32)wrapped_edge_cycles,
        "wrapped display VBlank starts at Y2");

  // A VBlank that starts on the field wrap (Y2=0) still lands on the wrap.
  gpu_reset(gpu);
  gpu->display_v_start = 0x100;
  gpu->display_v_end = 0;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)field_cycles,
        "wrapped Y2=0 VBlank edge waits for the field wrap");
  gpu->display_v_start = (u32)GPU_NTSC_FIELD_LINES;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)field_cycles,
        "always-VBlank display falls back to the field boundary");

  // Mid-field scanlines distance to the next VBlank edge directly.
  gpu_reset(gpu);
  gpu->scanline = 64;
  u64 const mid_field_cycles = gpu_lines_to_cycles(0x100 - 64);
  check(gpu_next_deadline_cycles(gpu, false) == (u32)mid_field_cycles,
        "mid-field GPU deadline measures scanlines to Y2");
  gpu->scanline = GPU_NTSC_FIELD_LINES - 3u;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)gpu_lines_to_cycles(3),
        "late-field deadline stops at the field wrap when no edge remains");

  arena_destroy(arena);
}

void test_machine_scheduled_timer_materialize() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);

  timers_write(&machine->timers, 4, 0, 2);
  timers_write(&machine->timers, 8, 1000, 2);
  machine->bus.immediate = false;

  machine_run(machine, 5000, false);
  u64 const now = machine->cpu.cycles_total;
  u16 const counter = (u16)bus_read16(&machine->bus, TIMERS_BASE);
  check(counter == (u16)now,
        "scheduled timer read materializes the elapsed counter");
  u16 const mode = (u16)bus_read16(&machine->bus, 0x1F801104);
  check((mode & (1u << 11)) != 0,
        "scheduled timer read reports the compare flag at the access cycle");
  u16 const mode_again = (u16)bus_read16(&machine->bus, 0x1F801104);
  check((mode_again & (1u << 11)) == 0,
        "mode read clears the materialized compare flag");

  // Prepare an overflow inside a manual elapsed interval and materialize it
  // only on the next register read.
  bus_write16(&machine->bus, 0x1F801104, 0);
  bus_write16(&machine->bus, TIMERS_BASE, 0xFF00);
  machine->cpu.cycles_total += 300;
  u16 const overflow_counter = (u16)bus_read16(&machine->bus, TIMERS_BASE);
  check(overflow_counter == 45,
        "overflow resets the counter before later elapsed ticks");
  u16 const overflow_mode = (u16)bus_read16(&machine->bus, 0x1F801104);
  check((overflow_mode & (1u << 12)) != 0,
        "overflow flag materializes on the access cycle");

  // A write materializes elapsed time first and anchors the reset counter at
  // the write cycle, so later reads do not replay time from before the write.
  machine->cpu.cycles_total += 50;
  bus_write16(&machine->bus, 0x1F801104, 0);
  machine->cpu.cycles_total += 10;
  u16 const anchored = (u16)bus_read16(&machine->bus, TIMERS_BASE);
  check(anchored == 10,
        "timer mode write anchors the materialized cursor at the write cycle");

  arena_destroy(arena);
}

static void run_precise_until(Machine* machine, u64 target_cycles) {
  u32 guard = 0;
  while (machine->cpu.cycles_total < target_cycles && guard++ < 100'000'000u) {
    machine_step(machine);
  }
  // Starting a scheduled session flushes the precise path's residual timer
  // batch without running the CPU, so register reads compare exact state.
  (void)machine_run(machine, 0, false);
}

static void check_timers_match(Machine* a, Machine* b,
                               char const* counter_label,
                               char const* mode_label) {
  for (u32 ch = 0; ch < (u32)TIMERS_COUNT; ch++) {
    u32 const counter_addr = TIMERS_BASE + ch * (u32)TIMERS_STRIDE;
    check(bus_read16(&a->bus, counter_addr) ==
              bus_read16(&b->bus, counter_addr),
          counter_label);
    check(bus_read16(&a->bus, counter_addr + 4) ==
              bus_read16(&b->bus, counter_addr + 4),
          mode_label);
  }
}

static void run_timer_differential(u16 const modes[3], u16 const targets[3],
                                   u16 const counters[3], u64 budget,
                                   bool quick_vblank, char const* label) {
  Arena* sched_arena = arena_create(64 << 20);
  Arena* precise_arena = arena_create(64 << 20);
  Machine* sched = machine_create(sched_arena, MachineConfig{});
  Machine* precise = machine_create(precise_arena, MachineConfig{});
  setup_nop_loop(sched, 0x00100000);
  setup_nop_loop(precise, 0x00100000);
  machine_set_spu_clock(sched, SpuClock::Host);
  machine_set_spu_clock(precise, SpuClock::Host);
  if (quick_vblank) {
    for (Machine* m : {sched, precise}) {
      m->gpu.display_v_start = 0;
      m->gpu.display_v_end = 10;
    }
  }
  for (u32 ch = 0; ch < 3; ch++) {
    u32 const base = ch * TIMERS_STRIDE;
    for (Machine* m : {sched, precise}) {
      timers_write(&m->timers, base + 4, modes[ch], 2);
      timers_write(&m->timers, base + 8, targets[ch], 2);
      timers_write(&m->timers, base + 0, counters[ch], 2);
      m->bus.immediate = false;
    }
  }

  machine_run(sched, budget, false);
  u64 const target_cycles = sched->cpu.cycles_total;
  run_precise_until(precise, target_cycles);
  check(precise->cpu.cycles_total == target_cycles,
        "precise timer reference reaches the scheduled cycle");

  check_timers_match(sched, precise, label, label);
  arena_destroy(sched_arena);
  arena_destroy(precise_arena);
}

void test_wait_loop_fast_forward() {
  // Pure-read predicate: mapped RAM and side-effect-free status registers are
  // allowed; FIFO/data ports and timer counters are not.
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  check(bus_spin_read_pure(bus, 0x00100000u, 4), "ram poll read is pure");
  check(bus_spin_read_pure(bus, 0x1F801070u, 4), "i_stat poll read is pure");
  check(bus_spin_read_pure(bus, 0x1F801080u, 4), "dma poll read is pure");
  check(!bus_spin_read_pure(bus, 0x1F801814u, 4),
        "gpustat poll read is not pure (line parity has no deadline)");
  check(!bus_spin_read_pure(bus, 0x1F801810u, 4), "gpu read fifo not pure");
  check(!bus_spin_read_pure(bus, 0x1F801100u, 4), "timer counter not pure");
  check(!bus_spin_read_pure(bus, 0x1F801801u, 1), "cd result fifo not pure");

  machine_set_spu_clock(machine, SpuClock::Host);
  setup_fast_vblank(machine);
  emit_wait_vblank_loop(machine);
  CachedBlock* poll =
      code_cache_lookup(&machine->cache, bus, WAIT_LOOP_POLL_PC, nullptr, 0);
  check(poll != nullptr && (poll->flags & BLOCK_FLAG_SPIN) != 0,
        "pure poll loop marked as spin candidate");

  machine_run(machine, 100'000, false);
  check(bus_read32(bus, WAIT_LOOP_MARKER_ADDR) == WAIT_LOOP_MARKER_VALUE,
        "scheduled block path leaves the poll loop on vblank");
  check(machine->cpu.cycles_total >= 100'000,
        "scheduled run consumes the cycle budget");

  // A store in the loop prevents the spin candidate flag.
  u32 store_loop = 0x00100440;
  bus_write32(bus, store_loop + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, store_loop + 4, 0xAC080000); // sw t0, 0(zero)
  write_jump(machine, store_loop + 8, store_loop);
  bus_write32(bus, store_loop + 12, 0);
  CachedBlock* store_block =
      code_cache_lookup(&machine->cache, bus, store_loop, nullptr, 0);
  check(store_block != nullptr && (store_block->flags & BLOCK_FLAG_SPIN) == 0,
        "store loop is not a spin candidate");
  arena_destroy(arena);

  // A prepared-stats run exercises the non-JIT prepared path and records
  // skipped wait-loop cycles.
  Arena* stats_arena = arena_create(64 << 20);
  Machine* stats_machine = machine_create(stats_arena, MachineConfig{});
  machine_set_spu_clock(stats_machine, SpuClock::Host);
  setup_fast_vblank(stats_machine);
  emit_wait_vblank_loop(stats_machine);
  ExecutionStats stats{};
  stats.now_ticks = machine_profile_now_ticks;
  stats.ticks_per_second = machine_profile_tsc_hz();
  stats_machine->cache.stats = &stats;
  machine_run(stats_machine, 100'000, false);
  check(bus_read32(&stats_machine->bus, WAIT_LOOP_MARKER_ADDR) ==
            WAIT_LOOP_MARKER_VALUE,
        "prepared block path leaves the poll loop on vblank");
  check(stats.spin_cycles > 0, "prepared block path fast-forwards poll loop");
  arena_destroy(stats_arena);

  // Precise stepping leaves the same loop and marker state.
  Arena* precise_arena = arena_create(64 << 20);
  Machine* precise = machine_create(precise_arena, MachineConfig{});
  machine_set_spu_clock(precise, SpuClock::Host);
  setup_fast_vblank(precise);
  emit_wait_vblank_loop(precise);
  run_precise_until(precise, 100'000);
  check(bus_read32(&precise->bus, WAIT_LOOP_MARKER_ADDR) ==
            WAIT_LOOP_MARKER_VALUE,
        "precise path leaves the poll loop on vblank");
  arena_destroy(precise_arena);
}

void test_scheduler_zero_cycle_device_deadlines() {
  // A deferred MDEC-out retry can arm with zero remaining cycles. The
  // scheduler must service that zero-delay deadline instead of spinning at
  // the same cycle.
  Arena* dma_arena = arena_create(64 << 20);
  Machine* dma_machine = machine_create(dma_arena, MachineConfig{});
  machine_set_spu_clock(dma_machine, SpuClock::Host);
  setup_nop_loop(dma_machine, 0x00100000);
  dma_machine->mdec.decoding = true;
  dma_machine->mdec.decode_cycles = 0;
  dma_machine->dma.channel[DMA_CHANNEL_MDEC_OUT].chcr = DMA_CHCR_START;
  dma_machine->dma.channel[DMA_CHANNEL_MDEC_OUT].bcr = 1;
  dma_machine->dma.mdec_wait_active = true;
  dma_machine->dma.mdec_wait_cycles = 0;
  machine_run(dma_machine, 256, false);
  check(dma_machine->cpu.cycles_total >= 256,
        "scheduler advances past a zero-cycle DMA deadline");
  check(dma_machine->dma.mdec_wait_active &&
            dma_machine->dma.mdec_wait_cycles > 0,
        "zero-cycle MDEC-out wait re-arms for a later retry");
  arena_destroy(dma_arena);

  // A macroblock whose budget already elapsed has a zero-cycle MDEC deadline.
  Arena* mdec_arena = arena_create(64 << 20);
  Machine* mdec_machine = machine_create(mdec_arena, MachineConfig{});
  machine_set_spu_clock(mdec_machine, SpuClock::Host);
  setup_nop_loop(mdec_machine, 0x00100000);
  mdec_load_tables(mdec_machine);
  MdecTestStream stream{};
  for (u32 block = 0; block < 6; block++) {
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  }
  u32 const words = (stream.count + 1u) / 2u;
  bus_write32(&mdec_machine->bus, MDEC_BASE,
              (1u << 29) | (2u << 27) | (1u << 25) | words);
  for (u32 i = 0; i < words; i++) {
    u32 lo = stream.halfwords[i * 2u];
    u32 hi = (i * 2u + 1u < stream.count) ? stream.halfwords[i * 2u + 1u]
                                          : 0xFE00u;
    bus_write32(&mdec_machine->bus, MDEC_BASE, lo | (hi << 16));
  }
  check(mdec_machine->mdec.decoding, "MDEC decode is draining before the run");
  mdec_machine->mdec.decode_cycles = MDEC_MB_CYCLES;
  machine_run(mdec_machine, 1, false);
  check(mdec_machine->mdec.output_bytes > 0,
        "zero-cycle MDEC deadline drains the due macroblock");
  arena_destroy(mdec_arena);
}

void test_machine_scheduled_timers_differential() {
  // Budgets are multiples of both the 64-cycle cache block and the 768-cycle
  // precise timer batch, so the precise path has no residual batch to flush.
  u16 system_modes[3] = {0, 0, 0};
  u16 compare_targets[3] = {1000, 0, 0};
  u16 compare_counters[3] = {0, 0, 0};
  run_timer_differential(system_modes, compare_targets, compare_counters, 2304,
                         false, "free-running compare matches precise");

  u16 overflow_targets[3] = {0, 0, 0};
  run_timer_differential(system_modes, overflow_targets, compare_counters,
                         69888, false, "overflow matches precise");

  u16 prescale_modes[3] = {0, 0, 1 << 9};
  run_timer_differential(prescale_modes, compare_targets, compare_counters,
                         19968, false, "prescaler matches precise");

  u16 dotclock_modes[3] = {1 << 8, 0, 0};
  run_timer_differential(dotclock_modes, compare_targets, compare_counters,
                         19968, false, "dotclock matches precise");

  u16 hblank_source_modes[3] = {0, 1 << 8, 0};
  run_timer_differential(hblank_source_modes, compare_targets, compare_counters,
                         9984, false, "Tim1 hblank source matches precise");

  u16 hblank_gate_modes[3] = {3, 0, 0};
  run_timer_differential(hblank_gate_modes, compare_targets, compare_counters,
                         9984, false, "Timer0 hblank gating matches precise");

  u16 vblank_gate_modes[3] = {0, 7, 0}; // Timer1 GATF=1, GATM=3
  run_timer_differential(vblank_gate_modes, compare_targets, compare_counters,
                         29952, true,
                         "Timer1 vblank gating start matches precise");
}

void test_machine_scheduled_gpu_wakes() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);
  MachineProfile profile{};
  machine->profile = &profile;
  machine->gpu.frame_ready = false;

  machine_run(machine, 600'000, true);
  u64 const expected_field = gpu_lines_to_cycles(GPU_NTSC_FIELD_LINES);
  check(machine->gpu.frame_ready, "scheduled field completes under host clock");
  check(machine->cpu.cycles_total >= expected_field &&
            machine->cpu.cycles_total <= expected_field + BLOCK_MAX_OPS,
        "scheduled field cycles stay within one block");
  check(profile.services > 0 && profile.services < 100,
        "coalesced GPU and timer deadlines skip per-scanline wakes");

  // A timer consuming hblank ticks restores per-scanline GPU deadlines.
  machine_reset(machine);
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);
  profile = {};
  machine->profile = &profile;
  timers_write(&machine->timers, TIMERS_STRIDE + 4, 1 << 8, 2);
  timers_write(&machine->timers, TIMERS_STRIDE + 8, 0xFFFF, 2);
  machine->bus.immediate = false;
  machine_run(machine, 10'000, false);
  check(profile.services >= 4 && profile.services <= 8,
        "hblank timer drives one GPU wake per crossed scanline");
  u16 const timer1_count = (u16)bus_read16(&machine->bus, 0x1F801110);
  check(timer1_count == (u16)machine->gpu.hblank_count,
        "Timer1 hblank source receives every crossed scanline");

  // Trace sampling keeps its 768-cycle cap when no other deadlines exist.
  machine_reset(machine);
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);
  char const* trace_path = "slopstation_trace_sched_test.txt";
  std::remove(trace_path);
  TraceDev trace{};
  check(trace_dev_open(&trace, trace_path, 0), "scheduled trace opens");
  machine->trace_dev = &trace;
  machine->gpu.field_index = 0;
  machine_run(machine, 3000, false);
  check(trace.samples >= 3 && trace.samples <= 5,
        "trace deadline samples at the 768-cycle cap");
  trace_dev_field_end(&trace);
  trace_dev_close(&trace);
  machine->trace_dev = nullptr;
  std::remove(trace_path);

  arena_destroy(arena);
}

void test_machine_scheduled_sio0() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);

  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0001);
  bus_write8(&machine->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x01);
  check(machine->sio0.irq_wait_cycles == SIO0_TRANSFER_CYCLES,
        "sio0 poll arms the controller window");
  machine->bus.immediate = false;

  machine_run(machine, SIO0_TRANSFER_CYCLES, false);
  u32 const irq7 = 1u << INTERRUPTS_IRQ_CONTROLLER;
  check(machine->cpu.cycles_total >= SIO0_TRANSFER_CYCLES &&
            machine->cpu.cycles_total <= SIO0_TRANSFER_CYCLES + BLOCK_MAX_OPS,
        "scheduled run stops at the sio0 window expiry");
  check((bus_read16(&machine->bus, INTERRUPTS_BASE) & irq7) != 0,
        "sio0 request raised at window expiry");
  check((bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_STAT) &
         SIO0_STAT_IRQ) != 0,
        "sio0 status reports the materialized request");

  // Stale acknowledge before expiry does not cancel the window.
  Arena* stale_arena = arena_create(64 << 20);
  Machine* stale = machine_create(stale_arena, MachineConfig{});
  setup_nop_loop(stale, 0x00100000);
  machine_set_spu_clock(stale, SpuClock::Host);
  bus_write16(&stale->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0001);
  bus_write8(&stale->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x01);
  bus_write16(&stale->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0010); // stale ack
  stale->bus.immediate = false;
  machine_run(stale, SIO0_TRANSFER_CYCLES, false);
  check((bus_read16(&stale->bus, INTERRUPTS_BASE) & irq7) != 0,
        "stale acknowledge leaves the sio0 window armed");

  // A later address byte re-arms a fresh window after the packet reset.
  bus_write16(&stale->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0003); // /CS high
  bus_write16(&stale->bus, SIO0_BASE + SIO0_OFFSET_CTRL,
              0x0001); // falling /CS resets packet
  bus_write8(&stale->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x01);
  check(stale->sio0.irq_wait_cycles == SIO0_TRANSFER_CYCLES,
        "later sio0 byte re-arms the transfer window");

  // Reading status after a block overshoots the window materializes it.
  Arena* over_arena = arena_create(64 << 20);
  Machine* over = machine_create(over_arena, MachineConfig{});
  setup_nop_loop(over, 0x00100000);
  machine_set_spu_clock(over, SpuClock::Host);
  bus_write16(&over->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0001);
  bus_write8(&over->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x01);
  over->bus.immediate = false;
  machine_run(over, 1, false);
  over->cpu.cycles_total += SIO0_TRANSFER_CYCLES;
  u16 const stat = (u16)bus_read16(&over->bus, SIO0_BASE + SIO0_OFFSET_STAT);
  check((stat & SIO0_STAT_IRQ) != 0 && over->sio0.irq,
        "sio0 status read materializes a crossed window");
  bus_write16(&over->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0010);
  check(!over->sio0.irq, "materialized sio0 request clears through CTRL.4");

  arena_destroy(over_arena);
  arena_destroy(stale_arena);
  arena_destroy(arena);
}

void test_cdrom_deadlines() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  Machine* machine = machine_create(arena, MachineConfig{.disc = &disc});
  check(cdrom_next_event_cycles(&machine->cdrom) == 0xFFFFFFFFu,
        "idle disc contributes no CD-ROM deadline");
  machine_reset(machine);
  check(cdrom_next_event_cycles(&machine->cdrom) == 0xFFFFFFFFu,
        "empty drive contributes no CD-ROM deadline");

  machine->cdrom.command_timer = 123;
  check(cdrom_next_event_cycles(&machine->cdrom) == 123,
        "command pickup deadline");
  machine->cdrom.command_timer = 0;
  machine->cdrom.promote_timer = 45;
  check(cdrom_next_event_cycles(&machine->cdrom) == 45,
        "response promotion deadline");
  machine->cdrom.promote_timer = 0;
  machine->cdrom.seeking = true;
  machine->cdrom.seek_timer = CDROM_SEEK_CYCLES;
  check(cdrom_next_event_cycles(&machine->cdrom) == CDROM_SEEK_CYCLES,
        "seek completion deadline");
  machine->cdrom.seeking = false;
  machine->cdrom.reading = true;
  machine->cdrom.sector_timer = CDROM_SECTOR_CYCLES;
  check(cdrom_next_event_cycles(&machine->cdrom) == CDROM_SECTOR_CYCLES,
        "sector delivery deadline");
  machine->cdrom.reading = false;
  machine->cdrom.busy = true;
  machine->cdrom.command = CDROM_CMD_NOP;
  machine->cdrom.command_timer = 0;
  machine->cdrom.cause = CDROM_CAUSE_NONE;
  check(cdrom_next_event_cycles(&machine->cdrom) == 0,
        "runnable queued command reports zero deadline");
  machine->cdrom.cause = CDROM_CAUSE_ACK;
  check(cdrom_next_event_cycles(&machine->cdrom) == 0xFFFFFFFFu,
        "cause-visible idle drive reports no deadline");

  arena_destroy(arena);
}

void test_machine_scheduled_cdrom() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  setup_single_track_disc(arena, &disc, 200, DISC_USER_DATA_SIZE);
  MachineConfig config{.disc = &disc};
  Machine* machine = machine_create(arena, config);
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);

  // Command pickup expires at the scheduled cycle.
  bus_write8(&machine->bus, CDROM_REG_RESPONSE, CDROM_CMD_NOP);
  u32 const pickup = machine->cdrom.command_timer;
  check(pickup == CDROM_COMMAND_CYCLES + CDROM_DISC_PICKUP_EXTRA,
        "scheduled cd command arms the pickup timer");
  machine->bus.immediate = false;
  machine_run(machine, pickup, false);
  check(machine->cpu.cycles_total >= pickup &&
            machine->cpu.cycles_total <= pickup + BLOCK_MAX_OPS,
        "scheduled run stops at the cd pickup deadline");
  check(machine->cdrom.cause == CDROM_CAUSE_ACK && !machine->cdrom.busy,
        "cd command completes at pickup expiry");

  // A register read materializes an expired pickup timer without polling.
  Arena* mat_arena = arena_create(64 << 20);
  Machine* mat = machine_create(mat_arena, config);
  setup_nop_loop(mat, 0x00100000);
  machine_set_spu_clock(mat, SpuClock::Host);
  machine_run(mat, 1, false);
  bus_write8(&mat->bus, CDROM_REG_RESPONSE, CDROM_CMD_NOP);
  u32 const pickup2 = mat->cdrom.command_timer;
  mat->bus.immediate = false;
  mat->cpu.cycles_total += pickup2;
  u8 const hsts = (u8)bus_read8(&mat->bus, CDROM_REG_INDEX);
  check(mat->cdrom.cause == CDROM_CAUSE_ACK && (hsts & 0x80) == 0,
        "cd status read materializes an expired pickup timer");

  // Seek completion lands on the seek timer deadline.
  Arena* seek_arena = arena_create(64 << 20);
  Machine* seek = machine_create(seek_arena, config);
  setup_nop_loop(seek, 0x00100000);
  machine_set_spu_clock(seek, SpuClock::Host);
  Cdrom* sc = &seek->cdrom;
  sc->motor_on = true;
  sc->seeking = true;
  sc->target_lba = 5;
  sc->seek_timer = CDROM_SEEK_CYCLES;
  seek->bus.immediate = false;
  machine_run(seek, CDROM_SEEK_CYCLES, false);
  check(seek->cpu.cycles_total >= (u64)CDROM_SEEK_CYCLES &&
            seek->cpu.cycles_total <=
                (u64)CDROM_SEEK_CYCLES + (u64)BLOCK_MAX_OPS,
        "scheduled run stops at seek completion");
  check(!sc->seeking && (cdrom_status(sc) & CDROM_STAT_SEEKING) == 0 && sc->position_lba == 5 &&
            sc->position_valid,
        "seek completes at its timer deadline");
  check(sc->cause == CDROM_CAUSE_COMPLETE, "seek completion becomes visible");

  // Active reading delivers sectors at the exact sector period.
  Arena* read_arena = arena_create(64 << 20);
  Disc read_disc{};
  setup_single_track_disc(read_arena, &read_disc, 200, DISC_USER_DATA_SIZE);
  Machine* read = machine_create(read_arena, MachineConfig{.disc = &read_disc});
  setup_nop_loop(read, 0x00100000);
  machine_set_spu_clock(read, SpuClock::Host);
  Cdrom* rc = &read->cdrom;
  rc->motor_on = true;
  rc->position_lba = 0;
  rc->position_valid = true;
  rc->reading = true;
  rc->sector_timer = CDROM_SECTOR_CYCLES;
  read->bus.immediate = false;
  machine_run(read, CDROM_SECTOR_CYCLES, false);
  check(read->cpu.cycles_total >= (u64)CDROM_SECTOR_CYCLES &&
            read->cpu.cycles_total <=
                (u64)CDROM_SECTOR_CYCLES + (u64)BLOCK_MAX_OPS,
        "scheduled run stops at the sector period");
  check(rc->cause == CDROM_CAUSE_DATA && rc->position_lba == 1 &&
            rc->last_data_lba == 0,
        "first sector is ready at the sector period");
  machine_run(read, CDROM_SECTOR_CYCLES, false);
  check(rc->cause == CDROM_CAUSE_DATA && rc->position_lba == 2,
        "next sector period keeps the pending data cause and skips ahead");
  check(cdrom_next_event_cycles(rc) != 0xFFFFFFFFu,
        "active reading remains scheduled");

  // Clearing a visible cause runs a queued command immediately.
  Arena* clear_arena = arena_create(64 << 20);
  Machine* clear = machine_create(clear_arena, config);
  setup_nop_loop(clear, 0x00100000);
  machine_set_spu_clock(clear, SpuClock::Host);
  clear->cache.enabled = false;
  machine_run(clear, 1, false);
  Cdrom* cc = &clear->cdrom;
  cc->cause = CDROM_CAUSE_ACK;
  cc->busy = true;
  cc->command = CDROM_CMD_NOP;
  cc->command_timer = 0;
  cc->command_pickup = 0;
  cc->promote_timer = 0;
  cc->param_count = 0;
  bus_write8(&clear->bus, CDROM_REG_INDEX, 1);
  bus_write8(&clear->bus, CDROM_REG_REQUEST, 0x07);
  check(cc->cause == CDROM_CAUSE_NONE &&
            cc->promote_timer == CDROM_PROMOTE_CYCLES,
        "clearing cause arms response promotion");
  machine_run(clear, 1, false);
  check(!cc->busy && cc->cause == CDROM_CAUSE_ACK,
        "queued command runs immediately after the cause clear");

  // A queued response still waits for the promotion timer.
  Arena* promo_arena = arena_create(64 << 20);
  Machine* promo = machine_create(promo_arena, config);
  setup_nop_loop(promo, 0x00100000);
  machine_set_spu_clock(promo, SpuClock::Host);
  Cdrom* pc = &promo->cdrom;
  pc->cause = CDROM_CAUSE_ACK;
  pc->pending_count = 1;
  pc->pending[0].cause = CDROM_CAUSE_COMPLETE;
  pc->pending[0].count = 1;
  pc->pending[0].bytes[0] = 0x42;
  bus_write8(&promo->bus, CDROM_REG_INDEX, 1);
  bus_write8(&promo->bus, CDROM_REG_REQUEST, 0x07);
  pc->promote_timer = CDROM_PROMOTE_CYCLES;
  promo->bus.immediate = false;
  machine_run(promo, CDROM_PROMOTE_CYCLES, false);
  check(pc->cause == CDROM_CAUSE_COMPLETE,
        "queued response becomes visible at the promotion deadline");

  arena_destroy(promo_arena);
  arena_destroy(clear_arena);
  arena_destroy(read_arena);
  arena_destroy(seek_arena);
  arena_destroy(mat_arena);
  arena_destroy(arena);
}

void test_machine_scheduled_integration() {
  Arena* sched_arena = arena_create(64 << 20);
  Arena* precise_arena = arena_create(64 << 20);
  Disc disc{};
  setup_single_track_disc(sched_arena, &disc, 200, DISC_USER_DATA_SIZE);

  AudioFrameCounter sched_frames{};
  AudioFrameCounter precise_frames{};
  SpuAudioSink sched_sink{.push = count_audio_frames, .ctx = &sched_frames};
  SpuAudioSink precise_sink{.push = count_audio_frames, .ctx = &precise_frames};
  MachineConfig sched_config{.disc = &disc, .audio_sink = &sched_sink};
  MachineConfig precise_config{.disc = &disc, .audio_sink = &precise_sink};
  Machine* sched = machine_create(sched_arena, sched_config);
  Machine* precise = machine_create(precise_arena, precise_config);
  sched->scheduler_validate = true;
  setup_nop_loop(sched, 0x00100000);
  setup_nop_loop(precise, 0x00100000);
  mdec_load_tables(sched);
  mdec_load_tables(precise);

  // Timer0: repeating compare with target reset, toggle mode, and interrupt.
  for (Machine* m : {sched, precise}) {
    timers_write(&m->timers, 4, (1u << 3) | (1u << 4) | (1u << 6) | (1u << 7),
                 2);
    timers_write(&m->timers, 8, 1000, 2);
    // SIO0 controller poll arms the transfer window.
    bus_write16(&m->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0001);
    bus_write8(&m->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x01);
    // CD command pickup.
    bus_write8(&m->bus, CDROM_REG_RESPONSE, CDROM_CMD_NOP);
    // DMA delay.
    m->dma.delay_active = true;
    m->dma.delay_cycles = 500;
  }

  MdecTestStream stream{};
  for (u32 block = 0; block < 6; block++) {
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  }
  u32 const words = (stream.count + 1u) / 2u;
  for (Machine* m : {sched, precise}) {
    bus_write32(&m->bus, MDEC_BASE,
                (1u << 29) | (2u << 27) | (1u << 25) | words);
    for (u32 i = 0; i < words; i++) {
      u32 lo = stream.halfwords[i * 2u];
      u32 hi = (i * 2u + 1u < stream.count) ? stream.halfwords[i * 2u + 1u]
                                            : 0xFE00u;
      bus_write32(&m->bus, MDEC_BASE, lo | (hi << 16));
    }
    m->bus.immediate = false;
  }

  machine_run(sched, 95'232, false);
  u64 const target_cycles = sched->cpu.cycles_total;
  run_precise_until(precise, target_cycles);
  check(precise->cpu.cycles_total == target_cycles,
        "integration precise run reaches the scheduled cycle");

  check_timers_match(sched, precise,
                     "integration timer counter matches precise",
                     "integration timer mode matches precise");
  check(sched->interrupts.status == precise->interrupts.status,
        "integration interrupt status matches precise");
  check(sched->sio0.irq == precise->sio0.irq &&
            sched->sio0.irq_wait_cycles == precise->sio0.irq_wait_cycles,
        "integration sio0 request matches precise");
  check(sched->cdrom.cause == precise->cdrom.cause &&
            sched->cdrom.busy == precise->cdrom.busy &&
            sched->cdrom.command_timer == precise->cdrom.command_timer &&
            sched->cdrom.interrupt_spacing == precise->cdrom.interrupt_spacing,
        "integration cdrom state matches precise");
  check(!sched->dma.delay_active && !precise->dma.delay_active,
        "integration dma delay completed in both paths");
  check(sched->mdec.decoding == precise->mdec.decoding &&
            sched->mdec.output_bytes == precise->mdec.output_bytes &&
            sched->mdec.output_read == precise->mdec.output_read,
        "integration mdec completion matches precise");
  check(sched->mdec.output_bytes >= 64,
        "integration mdec output covers the 64-byte comparison window");
  u32 const compare_bytes = 64;
  check(memcmp(sched->mdec.output, precise->mdec.output, compare_bytes) == 0,
        "integration mdec output matches precise");
  spu_flush(&sched->spu);
  spu_flush(&precise->spu);
  check(sched_frames.frames == precise_frames.frames && sched_frames.frames > 0,
        "integration spu frames match precise");
  check(sched->spu.cycle_accum == precise->spu.cycle_accum,
        "integration spu sample remainder matches precise");

  arena_destroy(sched_arena);
  arena_destroy(precise_arena);
}
