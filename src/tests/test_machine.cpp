#include "base.h"
#include "machine.h"
#include "test_support.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>

// SPUSTAT bit 6 latches the SPU IRQ. ps1_docs/spu/soundprocessingunitspu.md
inline constexpr u32 SPU_STATUS_IRQ = 1u << 6;

void test_cpu_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Cpu* cpu = &machine->cpu;

  check(run_one_instruction(machine, 0x00100000, 0) == 1, "cached nop cycles");

  cpu->gpr[4] = 0x00100000;
  check(run_one_instruction(machine, 0x00100010, 0x8C820000) == 7,
        "ram load cycles");

  cpu->gpr[4] = 0x1F800000;
  check(run_one_instruction(machine, 0x00100010, 0x8C820000) == 1,
        "scratchpad load cycles");

  cpu->gpr[4] = INTERRUPTS_BASE;
  check(run_one_instruction(machine, 0x00100010, 0x8C820000) == 5,
        "on-die load cycles");

  cpu->gpr[4] = 0x00100000;
  cpu->gpr[2] = 0x12345678;
  check(run_one_instruction(machine, 0x00100010, 0xAC820000) == 1,
        "store cycles");

  check(run_one_instruction(machine, 0xBFC00000, 0) == 27, "bios fetch cycles");

  arena_destroy(arena);
}

void test_machine_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  machine->cpu.pc = 0x00100000;
  machine->cpu.next_pc = 0x00100004;
  machine->cpu.current_pc = 0x00100000;
  machine->gpu.frame_ready = false;

  u64 total = 0;
  u32 steps = 0;
  while (!machine->gpu.frame_ready && steps++ < 1'000'000) {
    total += machine_step(machine);
  }

  check(machine->gpu.frame_ready, "ntsc field completes");
  u64 expected = gpu_lines_to_cycles(GPU_NTSC_FIELD_LINES);
  check(total == expected, "machine cycles match the ntsc field");

  arena_destroy(arena);
}
void test_machine_watch() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(machine_watch_contains(machine, MACHINE_SIDELOAD_HOOK),
        "sideload watch present");
  check(machine_watch_contains(machine, 0x000000A0), "tty watch present");
  check(machine_watch_contains(machine, 0xA00000B0), "tty KSEG1 alias watch");
  check(!machine_watch_contains(machine, 0xBFC000A0),
        "bios rom alias not watched as tty");
  check(!machine_watch_contains(machine, 0x00100000), "unwatched address");

  iz count = machine->watch_count;
  check(machine_add_watch_pc(machine, 0x00100000), "add watch pc");
  check(machine_watch_contains(machine, 0x00100000), "added watch present");
  check(machine_add_watch_pc(machine, 0x00100000), "duplicate watch accepted");
  check(machine->watch_count == count + 1, "duplicate watch not stored twice");

  arena_destroy(arena);
}

void test_machine_deadlines() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(gpu_next_scanline_cycles(&machine->gpu) == gpu_lines_to_cycles(1),
        "gpu next event from a clean line");
  machine->gpu.line_accumulator = GPU_NTSC_LINE_HALF_CYCLES - 1;
  check(gpu_next_scanline_cycles(&machine->gpu) == 1,
        "gpu next event at line end");

  machine->spu.cycle_accum = 0;
  check(spu_next_sample_cycles(&machine->spu) == SPU_SAMPLE_CYCLES,
        "spu next sample");
  machine->spu.cycle_accum = 100;
  check(spu_next_sample_cycles(&machine->spu) == SPU_SAMPLE_CYCLES - 100,
        "spu next sample partial");

  check(dma_next_event_cycles(&machine->dma) == 0xFFFFFFFFu,
        "idle dma deadline");
  machine->dma.delay_active = true;
  machine->dma.delay_cycles = 5;
  check(dma_next_event_cycles(&machine->dma) == 5, "dma delay deadline");
  machine->dma.irq_pending = true;
  machine->dma.irq_delay = 3;
  check(dma_next_event_cycles(&machine->dma) == 3, "dma irq deadline wins");

  arena_destroy(arena);
}
void test_machine_run_field() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine->gpu.frame_ready = false;

  u64 cycles = machine_run(machine, 4'000'000, true);
  u64 expected = gpu_lines_to_cycles(GPU_NTSC_FIELD_LINES);
  check(machine->gpu.frame_ready, "scheduled field completes");
  check(cycles >= expected - BLOCK_MAX_OPS &&
            cycles <= expected + BLOCK_MAX_OPS,
        "scheduled field cycles within one block");

  arena_destroy(arena);
}

void test_machine_run_budget() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);

  u64 cycles = machine_run(machine, 1000, false);
  check(cycles >= 1000 && cycles <= 1000 + BLOCK_MAX_OPS,
        "scheduled cycle budget");

  arena_destroy(arena);
}

void test_machine_run_spu() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);

  u64 cycles = machine_run(machine, SPU_SAMPLE_CYCLES, false);
  check(cycles >= SPU_SAMPLE_CYCLES &&
            cycles <= SPU_SAMPLE_CYCLES + (u32)BLOCK_MAX_OPS,
        "scheduled spu budget");
  check(machine->spu.cycle_accum == (u32)(cycles - SPU_SAMPLE_CYCLES),
        "scheduled spu sample boundary");

  arena_destroy(arena);
}
void test_machine_host_clock() {
  Arena* arena = arena_create(64 << 20);
  AudioFrameCounter counter{};
  SpuAudioSink sink{
      .push = count_audio_frames,
      .ctx = &counter,
  };

  MachineConfig config{
      .audio_sink = &sink,
  };
  Machine* machine = machine_create(arena, config);
  setup_nop_loop(machine, 0x00100000);

  u64 cycles = machine_run(machine, SPU_SAMPLE_CYCLES, false);
  spu_flush(&machine->spu);
  check(cycles >= SPU_SAMPLE_CYCLES, "cycle clock ran a sample");
  check(counter.frames == (u32)(cycles / SPU_SAMPLE_CYCLES),
        "cycle clock produced one frame per 768 cycles");
  check(machine->spu.cycle_accum == (u32)(cycles % SPU_SAMPLE_CYCLES),
        "cycle clock leaves the documented remainder");

  machine_set_spu_clock(machine, SpuClock::Host);
  counter.frames = 0;
  machine_run(machine, 4000, false);
  check(counter.frames == 0, "host clock produces nothing during a run");

  u64 before_sync = machine->cpu.cycles_total;
  machine_audio_sync(machine, 2205);
  check(counter.frames == 2205, "host clock produces the requested frames");
  check(machine->cpu.cycles_total == before_sync,
        "audio sync does not advance the cpu");
  check(machine->spu.stage_frames == 0, "audio sync flushes the stage");
  check(machine->spu.cycle_accum == 0, "host clock leaves no cycle remainder");

  arena_destroy(arena);
}
void test_spu_idle_observable_events() {
  Arena* arena = arena_create(64 << 20);
  AudioFrameCounter counter{};
  SpuAudioSink sink{
      .push = count_audio_frames,
      .ctx = &counter,
  };
  Machine* machine = machine_create(arena, MachineConfig{.audio_sink = &sink});
  setup_nop_loop(machine, 0x00100000);

  check(spu_sample_idle(&machine->spu), "fresh SPU is idle");
  check(spu_next_observable_cycles(&machine->spu) ==
            SPU_SAMPLE_CYCLES +
                (SPU_IDLE_BATCH_FRAMES - 1u) * (u32)SPU_SAMPLE_CYCLES,
        "idle deadline spans one silent batch");

  MachineProfile profile{};
  machine->profile = &profile;
  u64 cycles = machine_run(machine, 3u * SPU_SAMPLE_CYCLES, false);
  spu_flush(&machine->spu);
  check(profile.service_spu == 0,
        "idle cycle clock skips per-sample scheduler services");
  check(counter.frames == (u32)(cycles / SPU_SAMPLE_CYCLES),
        "idle batching emits one silent frame per sample boundary");
  check(machine->spu.cycle_accum == (u32)(cycles % SPU_SAMPLE_CYCLES),
        "idle batching preserves the sample remainder");
  machine->profile = nullptr;

  // Any observable source keeps the exact 768-cycle deadline.
  spu_write(&machine->spu, SPU_OFFSET_NON0, 1, 2);
  check(!spu_sample_idle(&machine->spu), "noise mask disables idle batching");
  check(spu_next_observable_cycles(&machine->spu) ==
            spu_next_sample_cycles(&machine->spu),
        "noise keeps the exact sample deadline");
  spu_write(&machine->spu, SPU_OFFSET_NON0, 0, 2);

  machine->spu.transfer_busy = true;
  check(!spu_sample_idle(&machine->spu), "busy transfer disables batching");
  check((spu_read(&machine->spu, SPU_OFFSET_SPUSTAT, 2) & SPU_STAT_BUSY) != 0,
        "SPUSTAT reports a busy transfer");
  machine->spu.transfer_busy = false;

  spu_write(&machine->spu, SPU_OFFSET_FIFO, 0x1234, 2);
  check(!spu_sample_idle(&machine->spu), "queued FIFO data disables batching");
  check((spu_read(&machine->spu, SPU_OFFSET_SPUSTAT, 2) & SPU_STAT_BUSY) != 0,
        "SPUSTAT reports queued FIFO data busy");
  machine->spu.fifo_count = 0;

  machine->spu.control = 0;
  machine->spu.control_irq_enable = 1;
  machine->spu.irq = true;
  check(!spu_sample_idle(&machine->spu),
        "observable latched SPU IRQ disables batching");
  check((spu_read(&machine->spu, SPU_OFFSET_SPUSTAT, 2) & SPU_STATUS_IRQ) != 0,
        "SPUSTAT reports the latched SPU IRQ");
  machine->spu.irq = false;
  machine->spu.control = 0;

  // Key-on becomes pending, then active with an IRQ address hit. Key-off is
  // pending until the next sample; loop-end without repeat clears active and
  // leaves ENDX/ENVX readable before the SPU becomes idle again.
  machine->spu.ram[0x100] = 0;
  machine->spu.ram[0x101] = (u8)SPU_ADPCM_LOOP_END;
  for (u32 i = 2; i < 16; i++) {
    machine->spu.ram[0x100 + i] = 0x11;
  }
  spu_write(&machine->spu, SPU_VOICE_VOLL * 2u, 0x3FFF, 2);
  spu_write(&machine->spu, SPU_VOICE_VOLR * 2u, 0x3FFF, 2);
  spu_write(&machine->spu, SPU_VOICE_PITCH * 2u, 0x3FFF, 2);
  spu_write(&machine->spu, SPU_VOICE_SSA * 2u, 0x100 / 8, 2);
  spu_write(&machine->spu, SPU_VOICE_ADSR1 * 2u, 0x000F, 2);
  spu_write(&machine->spu, SPU_VOICE_ADSR2 * 2u, 0x001F, 2);
  spu_write(&machine->spu, 0x180, 0x3FFF, 2); // MVOLL
  spu_write(&machine->spu, 0x182, 0x3FFF, 2); // MVOLR
  spu_write(&machine->spu, SPU_OFFSET_IRQA, 0x100 / 8, 2);
  spu_write(&machine->spu, SPU_OFFSET_SPUCNT, 0xC040, 2); // enable/unmute/IRQ
  spu_write(&machine->spu, SPU_OFFSET_KON0, 1, 2);

  check(!spu_sample_idle(&machine->spu), "pending key-on disables batching");
  check((machine->spu.pending_mask & 1u) != 0, "key-on is pending");
  check(spu_next_observable_cycles(&machine->spu) ==
            spu_next_sample_cycles(&machine->spu),
        "key-on keeps the exact sample deadline");

  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  check((machine->spu.pending_mask & 1u) == 0 &&
            (machine->spu.active_mask & 1u) != 0,
        "key-on activates the voice");
  check(machine->spu.irq, "IRQA reach latches the SPU IRQ");
  check((spu_read(&machine->spu, SPU_OFFSET_SPUSTAT, 2) & SPU_STATUS_IRQ) != 0,
        "SPUSTAT shows the IRQA-reached IRQ");
  check(spu_read(&machine->spu, 12, 2) == machine->spu.voice[0].env_level,
        "ENVX reads the current voice envelope");

  spu_write(&machine->spu, SPU_OFFSET_KOF0, 1, 2);
  check((machine->spu.pending_mask & 1u) != 0, "key-off is pending");
  check(!spu_sample_idle(&machine->spu), "pending key-off disables batching");

  u32 guard = 0;
  while ((machine->spu.active_mask & 1u) != 0 && guard++ < 32) {
    spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  }
  check((machine->spu.active_mask & 1u) == 0,
        "loop-end without repeat ends the voice");
  check((spu_read(&machine->spu, SPU_OFFSET_ENDX0, 2) & 1u) != 0,
        "ENDX reports the ended voice");

  spu_write(&machine->spu, SPU_OFFSET_SPUCNT, 0xC000, 2);
  check(spu_sample_idle(&machine->spu),
        "SPU returns to idle after voice end and IRQ clear");

  arena_destroy(arena);

  // The machine's CD source predicate disables batching only while CD-DA or
  // XA actually has a frame source advancing.
  Arena* cd_arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  Machine* cd_machine = machine_create(cd_arena, MachineConfig{.disc = &disc});
  check(spu_sample_idle(&cd_machine->spu),
        "mounted but silent disc keeps the SPU idle");
  cd_machine->cdrom.playing = true;
  check(!spu_sample_idle(&cd_machine->spu),
        "CD-DA playback keeps exact SPU samples");
  cd_machine->cdrom.playing = false;
  cd_machine->cdrom.xa_active = true;
  check(!spu_sample_idle(&cd_machine->spu),
        "XA playback keeps exact SPU samples");
  cd_machine->cdrom.xa_active = false;
  check(spu_sample_idle(&cd_machine->spu), "idle disc restores SPU batching");
  arena_destroy(cd_arena);
}
struct AudioHash {
  u64 frames;
  u64 hash;
};

static void hash_audio_frame(void* ctx, s16 const* frames, u32 frame_count) {
  AudioHash* out = (AudioHash*)ctx;
  for (u32 i = 0; i < frame_count; i++) {
    out->hash = out->hash * 0x100000001B3ull ^ (u16)frames[i * 2];
    out->hash = out->hash * 0x100000001B3ull ^ (u16)frames[i * 2 + 1];
  }
  out->frames += frame_count;
}

static void configure_active_voice(Machine* machine) {
  mem_zero(machine->spu.ram + 0x100, 16);
  machine->spu.ram[0x101] = (u8)SPU_ADPCM_LOOP_END;
  for (u32 i = 2; i < 16; i++) {
    machine->spu.ram[0x100 + i] = 0x11;
  }
  setup_nop_loop(machine, 0x00100000);
  bus_write16(&machine->bus, SPU_BASE + 0, 0x3FFF);
  bus_write16(&machine->bus, SPU_BASE + 2, 0x3FFF);
  bus_write16(&machine->bus, SPU_BASE + 4, 0x1000);
  bus_write16(&machine->bus, SPU_BASE + 6, 0x100 / 8);
  bus_write16(&machine->bus, SPU_BASE + 8, 0x000F);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_MVOLL, 0x3FFF);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_MVOLR, 0x3FFF);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_IRQA, 0x100 / 8);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_SPUCNT, 0xC040);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_KON0, 1);
  machine->bus.immediate = false;
}

void test_machine_host_audio_spu_irq() {
  Arena* arena = arena_create(64 << 20);
  AudioFrameCounter counter{};
  SpuAudioSink sink{
      .push = count_audio_frames,
      .ctx = &counter,
  };
  Machine* machine = machine_create(arena, MachineConfig{.audio_sink = &sink});
  configure_active_voice(machine);
  machine_set_spu_clock(machine, SpuClock::Host);
  (void)machine_run(machine, 100, false);
  machine->irq_dirty = 0;
  machine->bus.immediate = false;

  machine_audio_sync(machine, 1);
  check(machine->spu.irq, "host-clock sample tick latches the IRQ address");
  check((machine->irq_dirty & MACHINE_IRQ_SPU) != 0,
        "host-clock audio sync marks the SPU IRQ source dirty");
  (void)machine_run(machine, 1, false);
  check((machine->interrupts.status & (1u << INTERRUPTS_IRQ_SPU)) != 0,
        "host-clock SPU IRQ reaches interrupt status");

  arena_destroy(arena);
}

void test_spu_active_scheduled() {
  Arena* sched_arena = arena_create(64 << 20);
  Arena* precise_arena = arena_create(64 << 20);
  AudioHash sched_audio{};
  AudioHash precise_audio{};
  SpuAudioSink sched_sink{.push = hash_audio_frame, .ctx = &sched_audio};
  SpuAudioSink precise_sink{.push = hash_audio_frame, .ctx = &precise_audio};
  Machine* sched =
      machine_create(sched_arena, MachineConfig{.audio_sink = &sched_sink});
  Machine* precise =
      machine_create(precise_arena, MachineConfig{.audio_sink = &precise_sink});
  configure_active_voice(sched);
  configure_active_voice(precise);
  sched->scheduler_validate = true;

  constexpr u64 BUDGET = 40'000;
  MachineProfile profile{};
  sched->profile = &profile;
  machine_run(sched, BUDGET, false);
  u64 const target = sched->cpu.cycles_total;
  u32 guard = 0;
  while (precise->cpu.cycles_total < target && guard++ < 100'000) {
    machine_step(precise);
  }
  check(precise->cpu.cycles_total == target,
        "precise active-SPU reference reaches scheduled cycle");
  spu_flush(&sched->spu);
  spu_flush(&precise->spu);

  check(profile.service_spu > 0, "active SPU wakes on sample deadlines");
  check(sched_audio.frames == precise_audio.frames && sched_audio.frames > 0,
        "active SPU scheduled frames match precise");
  check(sched_audio.hash == precise_audio.hash,
        "active SPU scheduled audio samples match precise");
  check(sched->spu.cycle_accum == precise->spu.cycle_accum,
        "active SPU scheduled remainder matches precise");
  check(sched->spu.active_mask == precise->spu.active_mask &&
            sched->spu.voice[0].endx == precise->spu.voice[0].endx,
        "active SPU voice state matches precise");
  check(sched->spu.voice[0].endx && precise->spu.voice[0].endx,
        "loop-end voice sets ENDX in both paths");
  check(spu_read(&sched->spu, SPU_OFFSET_ENDX0, 2) ==
            spu_read(&precise->spu, SPU_OFFSET_ENDX0, 2),
        "scheduled ENDX register matches precise");
  check(spu_read(&sched->spu, 12, 2) == spu_read(&precise->spu, 12, 2),
        "scheduled ENVX register matches precise");
  check(spu_read(&sched->spu, SPU_OFFSET_SPUSTAT, 2) ==
            spu_read(&precise->spu, SPU_OFFSET_SPUSTAT, 2),
        "scheduled SPUSTAT matches precise");
  check(sched->interrupts.status == precise->interrupts.status,
        "scheduled SPU IRQ status matches precise");

  arena_destroy(sched_arena);
  arena_destroy(precise_arena);
}
void test_machine_run_dma() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine->dma.delay_active = true;
  machine->dma.delay_cycles = 100;

  u64 cycles = machine_run(machine, 200, false);
  check(cycles >= 200 && cycles <= 200 + BLOCK_MAX_OPS, "scheduled dma budget");
  check(!machine->dma.delay_active, "scheduled dma deadline serviced");

  arena_destroy(arena);
}

void test_machine_run_watch() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  check(machine_add_watch_pc(machine, 0x00100004),
        "watch the second instruction");

  u64 cycles = machine_run(machine, 100, false);
  check(machine->cpu.pc == 0x00100004, "scheduled run stops at watch pc");
  check(cycles == 1, "scheduled run stops before the watched instruction");

  arena_destroy(arena);
}

void test_machine_run_immediate() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);

  machine->dma.control |= 1u << (DMA_CHANNEL_GPU * 4u + 3u);
  machine->dma.channel[DMA_CHANNEL_GPU].madr = 0;
  machine->dma.channel[DMA_CHANNEL_GPU].bcr = 1;
  bus_write32(&machine->bus, 0x1F801088, DMA_CHCR_START | DMA_CHCR_FORCE);
  check(machine->bus.immediate, "dma start sets immediate");

  machine_run(machine, 10, false);
  check((machine->dma.channel[DMA_CHANNEL_GPU].chcr &
         (DMA_CHCR_START | DMA_CHCR_FORCE)) == 0,
        "scheduled run services a dma start");
  check((machine->dma.pending_mask & (1u << DMA_CHANNEL_GPU)) == 0,
        "scheduled run clears dma pending");

  arena_destroy(arena);
}
