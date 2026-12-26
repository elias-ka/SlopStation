#pragma once

#include "base.h"
#include "block_cache.h"
#include "bus.h"
#include "cdrom.h"
#include "cpu.h"
#include "dma.h"
#include "gpu.h"
#include "interrupts.h"
#include "mdec.h"
#include "pad.h"
#include "sideload.h"
#include "sio0.h"
#include "sio1.h"
#include "spu.h"
#include "timers.h"
#include "trace_dev.h"

// Batching is a deliberate trade-off: the scheduled path keeps device time
// exact in total but only at event granularity, except for the GPU and DMA,
// which stay on instruction time. The original 32-cycle reasoning lives in
// `openspec/changes/archive/2026-11-19-fast-core/design.md`; the deadline
// scheduler now wakes on exact per-device events, so this constant bounds the
// precise path's timer batch and the trace sampling interval. 768 cycles is
// one SPU sample (~22.7 us), still well under a scanline (2152.5 cycles).
inline constexpr u32 MACHINE_DEVICE_BATCH_CYCLES = 768;

// Addresses the scheduled run must stop before executing so the caller can
// observe them: the PS-EXE sideload hook and the BIOS TTY call sites. TTY
// sites are matched by physical offset across the KUSEG/KSEG0/KSEG1 aliases.
enum : u32 {
  MACHINE_WATCH_COUNT = 16,
};

struct MachineConfig {
  u8 const* bios = nullptr;
  iz bios_len = 0;
  PadInputFn pad_input = nullptr;
  void* pad_input_ctx = nullptr;
  PadOutputFn pad_output = nullptr;
  void* pad_output_ctx = nullptr;
  Disc const* disc = nullptr;
  ConsoleRegion region = ConsoleRegion::America;
  SpuAudioSink* audio_sink = nullptr;
  bool trace_cd = false;
  // Each SIO0 port is populated independently. The defaults keep the existing
  // single-player machine: port 0 has a pad and a card, port 1 is empty.
  bool pad_present[2] = {true, false};
  bool card_present[2] = {true, false};
  // Optional 128 KiB memory-card images, loaded at creation and written back
  // by machine_save_cards.
  Str card_path[2] = {};
  // When the host can provide a 4 GiB guest-VA window, RAM and BIOS use its
  // shared views; otherwise they fall back to the arena. The scratchpad stays
  // in the arena.
  bool fastmem = true;
};

// Optional wall-time counters for `slopstation_bench --profile`. Null on every
// normal run, so the hot path pays only a pointer test per category.
struct MachineProfile {
  u64 cpu_ns;
  u64 gpu_ns;
  u64 timer_ns;
  u64 dma_ns;
  u64 spu_ns;
  u64 device_ns;
  u64 slow_sio_ns;
  u64 slow_cd_ns;
  u64 sync_gpu_ns;
  u64 sync_cd_ns;
  u64 sync_spu_ns;
  u64 sync_irq_ns;
  u64 services;
  u64 service_gpu;
  u64 service_timers;
  u64 service_sio0;
  u64 service_cdrom;
  u64 service_dma;
  u64 service_spu;
  u64 service_mdec;
  u64 service_trace;
};

u64 machine_profile_now_ns();
// Raw TSC ticks and their conversion rate. The execution-tier stats collect
// ticks in the hot path and convert once at report time, avoiding a division
// per block or instruction.
u64 machine_profile_now_ticks();
u64 machine_profile_tsc_hz();

// Sample-clock source. `Cycle` derives frames from CPU cycles and is the
// default for headless runs and tests. `Host` produces frames only when the
// frontend requests them, so audio follows the device instead of the field.
enum class SpuClock : u8 {
  Cycle = 0,
  Host,
};

// Cached scheduler deadlines and interrupt-source dirty tracking. A device bit
// means its cached absolute deadline must be recomputed from the current
// device state before the next scheduler target selection.
enum : u32 {
  MACHINE_DEVICE_GPU_BIT = 0,
  MACHINE_DEVICE_TIMERS_BIT = 1,
  MACHINE_DEVICE_SIO0_BIT = 2,
  MACHINE_DEVICE_CDROM_BIT = 3,
  MACHINE_DEVICE_DMA_BIT = 4,
  MACHINE_DEVICE_SPU_BIT = 5,
  MACHINE_DEVICE_MDEC_BIT = 6,
  MACHINE_DEVICE_TRACE_BIT = 7,
  MACHINE_DEVICE_COUNT = 8,
  MACHINE_DEVICE_GPU = 1u << MACHINE_DEVICE_GPU_BIT,
  MACHINE_DEVICE_TIMERS = 1u << MACHINE_DEVICE_TIMERS_BIT,
  MACHINE_DEVICE_SIO0 = 1u << MACHINE_DEVICE_SIO0_BIT,
  MACHINE_DEVICE_CDROM = 1u << MACHINE_DEVICE_CDROM_BIT,
  MACHINE_DEVICE_DMA = 1u << MACHINE_DEVICE_DMA_BIT,
  MACHINE_DEVICE_SPU = 1u << MACHINE_DEVICE_SPU_BIT,
  MACHINE_DEVICE_MDEC = 1u << MACHINE_DEVICE_MDEC_BIT,
  MACHINE_DEVICE_TRACE = 1u << MACHINE_DEVICE_TRACE_BIT,
  MACHINE_DEVICE_ALL = (1u << MACHINE_DEVICE_COUNT) - 1u,
};

enum : u32 {
  MACHINE_IRQ_GPU = 1u << 0,
  MACHINE_IRQ_CDROM = 1u << 1,
  MACHINE_IRQ_SPU = 1u << 2,
  MACHINE_IRQ_SIO0 = 1u << 3,
  MACHINE_IRQ_SIO1 = 1u << 4,
  MACHINE_IRQ_ALL = (MACHINE_IRQ_SIO1 << 1) - 1u,
};

struct Machine {
  Arena* persistent;
  // Which console the machine presents to software. Configuration, not device
  // state, so machine_reset leaves it alone.
  ConsoleRegion region;
  Str card_path[2];
  Bus bus;
  Cpu cpu;
  CodeCache cache;
  Gpu gpu;
  Cdrom cdrom;
  Interrupts interrupts;
  Dma dma;
  Timers timers;
  Sio0 sio0;
  Sio1 sio1;
  Spu spu;
  Mdec mdec;
  SpuClock spu_clock;
  u32 timer_irq_levels;
  u32 deadline_dirty;
  u32 irq_dirty;
  // Indexed by MACHINE_DEVICE_*_BIT.
  u64 deadline[MACHINE_DEVICE_COUNT];
  // Debug/bench validation: recompute every deadline and interrupt level on
  // each service and assert cached/full agreement.
  bool scheduler_validate;
  u32 device_cycles;       // cycles the devices have not consumed yet
  u32 device_hblank_ticks; // hblank events owed to the batched devices
  u32 device_vblank_ticks; // vblank events owed to the batched devices
  MachineProfile* profile;
  TraceDev* trace_dev; // null unless `--trace-dev` is active
  void (*debug_trace)(void* ctx, char const* region, u32 offset, bool write,
                      u32 value);
  void* debug_trace_ctx;
  u32 watch_pc[MACHINE_WATCH_COUNT];
  iz watch_count;
  u32 watch_hash[CPU_WATCH_HASH_SLOTS];
  u64 last_cycle[MACHINE_DEVICE_COUNT];
  bool scheduler_started;
  bool watch_ack;
  u8 io_regs[BUS_IO_REGION_SIZE];
};

Machine* machine_create(Arena* persistent, MachineConfig const& config);
// Releases OS resources owned by the machine (the guest window). The arena
// still owns the machine and its buffers; safe to call more than once.
void machine_destroy(Machine* machine);
void machine_reset(Machine* machine);
u32 machine_step(Machine* machine);

// Writes each configured memory-card image back to its host path. Called on a
// clean shutdown; a failed write is reported on stderr.
void machine_save_cards(Machine* machine);

// Selects the SPU sample clock. Call before the first field. The setter clears
// the cycle remainder and re-anchors the SPU cursor so a mode change cannot
// release a burst of owed samples.
void machine_set_spu_clock(Machine* machine, SpuClock clock);

// Host-clock step: produces exactly `frames` frames and flushes them. Only
// valid while the host clock is selected.
void machine_audio_sync(Machine* machine, u32 frames);

// Chunked host-clock advance used while guest code runs: produces `frames`
// frames without flushing the stage buffer and publishes any SPU interrupt
// level immediately, so register writes between chunks keep their ordering.
void machine_audio_advance(Machine* machine, u32 frames);

// Flushes host-clock staged frames at a field boundary.
void machine_audio_flush(Machine* machine);

// Scheduled fast path: run the CPU until the next device deadline, an
// observation PC, or `cycle_limit`. `stop_on_frame` returns at the field
// boundary so the frontend can present. The precise `machine_step` remains the
// reference path and resyncs device cursors when interleaved with this one.
u64 machine_run(Machine* machine, u64 cycle_limit, bool stop_on_frame);

bool machine_add_watch_pc(Machine* machine, u32 pc);
bool machine_watch_contains(Machine const* machine, u32 pc);

// Acknowledge the watch PC the last scheduled run stopped at. The next run
// executes that instruction, preserving the scheduler's device cursors.
void machine_ack_watch(Machine* machine);
