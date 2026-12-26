#include "session.h"

#include "debug_server.h"
#include "gpu.h"
#include "log.h"
#include "machine.h"
#include "sideload.h"
#include "tty.h"

#include <cstdio>

static void flush_tty(Tty* tty) {
  if (tty->len == 0) {
    return;
  }
  size_t const want = (size_t)tty->len;
  size_t const written = std::fwrite(tty->data, 1, want, stdout);
  if (written != want) {
    LOG_ERROR(Host, "TTY write failed ({} of {} bytes)", written, want);
    mem_move(tty->data, tty->data + written, want - written);
    tty->len = (iz)(want - written);
  } else if (std::fflush(stdout) != 0) {
    LOG_ERROR(Host, "TTY flush failed");
    tty->len = 0;
  } else {
    tty->len = 0;
  }
}

struct SideloadState {
  Str exe_data;
  bool pending = false;
};

enum class SideloadStep {
  Continue,
  Failed,
};

// Loads the PS-EXE once the BIOS has booted far enough to provide a kernel.
bool session_apply_sideload(Machine* machine, Str exe_data, DebugServer* debug,
                            bool break_at_entry) {
  SlopExe exe{};
  if (!slop_exe_load(machine, exe_data, &exe)) {
    LOG_ERROR(Host, "invalid PS-EXE");
    return false;
  }
  bool pal = machine->gpu.status_pal != 0;
  LOG_INFO(Host, "sideloaded EXE at entry {:08x} (video {})", exe.entry,
           pal ? "PAL" : "NTSC");
  std::fflush(stdout);
  if (debug && break_at_entry) {
    if (!debug_server_arm_entry(debug, exe.entry)) {
      LOG_ERROR(Host,
                "could not arm the entry breakpoint; the breakpoint table is "
                "full");
      return false;
    }
  }
  return true;
}

// Advances the boot-to-sideload handoff by the cycles the last run consumed.
// The BIOS boot lands on the shared sideload hook, where the PS-EXE replaces
// the shell.
static SideloadStep sideload_step(Machine* machine, SideloadState* sideload,
                                  u64 cycles, u64* boot_budget,
                                  DebugServer* debug, bool break_at_entry) {
  if (!sideload->pending) {
    return SideloadStep::Continue;
  }
  if (sideload_at_hook(machine->cpu.pc)) {
    sideload->pending = false;
    return session_apply_sideload(machine, sideload->exe_data, debug,
                                  break_at_entry)
               ? SideloadStep::Continue
               : SideloadStep::Failed;
  }
  if (*boot_budget <= cycles) {
    LOG_ERROR(Host, "BIOS did not reach the sideload hook");
    return SideloadStep::Failed;
  }
  *boot_budget -= cycles;
  return SideloadStep::Continue;
}

// The scheduled run stops before an observation PC. After the poller has seen
// it, acknowledge it so the next run executes that instruction without
// resetting the device cursors.
static void ack_watch(Machine* machine, SideloadState const* sideload) {
  if (!machine_watch_contains(machine, machine->cpu.pc)) {
    return;
  }
  bool at_hook = sideload_at_hook(machine->cpu.pc);
  if (at_hook && sideload->pending) {
    return;
  }
  machine_ack_watch(machine);
}

// One-shot dump of the pixel writer tags and VRAM for the requested field.
struct TagDump {
  Str path;
  bool done = false;
};

static void maybe_dump_tags(Machine* machine, TagDump* dump) {
  if (dump->path.len == 0 || dump->done || !machine->gpu.tag_ready) {
    return;
  }
  dump->done = true;

  CHECK(dump->path.len + 5 < FILE_PATH_CAPACITY);
  char path[FILE_PATH_CAPACITY];
  mem_copy(path, dump->path.data, dump->path.len);

  iz const bytes = (iz)sizeof(u16) * (iz)GPU_VRAM_PIXELS;
  mem_copy(path + dump->path.len, ".tags", 6);
  bool const tags_written = file_write({path, dump->path.len + 5},
                                       (u8 const*)machine->gpu.tag_snapshot,
                                       bytes);
  mem_copy(path + dump->path.len, ".vram", 6);
  bool const vram_written =
      file_write({path, dump->path.len + 5}, (u8 const*)machine->gpu.vram,
                 bytes);

  GpuDisplayArea area = gpu_display_area(&machine->gpu);
  LOG_INFO(Host, "trace: field {} tags {} vram {} display {},{} {}x{}",
           machine->gpu.field_index, tags_written ? "written" : "failed",
           vram_written ? "written" : "failed", area.x, area.y, area.width,
           area.height);
  std::fflush(stdout);
}

// Host-clock audio is produced in small CPU-progress chunks instead of one
// field-sized burst before the field runs. A KON/KOF pair (or other register
// writes) inside one guest frame therefore lands on distinct SPU samples, as
// it would on the cycle clock, while playback still follows the host queue.
static constexpr u64 HOST_AUDIO_CHUNK_CYCLES = 32768;

// Chunk size for the scheduled run when host audio is not pacing progress.
static constexpr u64 SCHEDULED_RUN_CYCLES = 4'000'000;

struct HostAudioPacer {
  u32 wanted;
  u32 produced;
  u32 field_cycles;
  u64 field_start_cycle;
  u64 last_cycle;
};

static void host_audio_begin(HostAudioPacer* pacer, HostFrontend const& host,
                             Machine* machine) {
  *pacer = {};
  if (machine->spu_clock != SpuClock::Host || !host.audio_wanted) {
    return;
  }
  pacer->wanted = host.audio_wanted(host.ctx);
  if (pacer->wanted == 0) {
    return;
  }
  pacer->field_cycles = gpu_next_field_cycles(&machine->gpu);
  if (pacer->field_cycles == 0) {
    pacer->field_cycles = 1;
  }
  pacer->field_start_cycle = machine->cpu.cycles_total;
  pacer->last_cycle = pacer->field_start_cycle;
}

static void host_audio_step(HostAudioPacer* pacer, Machine* machine,
                            bool finish_field) {
  if (pacer->wanted == 0 || pacer->produced >= pacer->wanted) {
    return;
  }
  u64 const now = machine->cpu.cycles_total;
  if (!finish_field && now - pacer->last_cycle < HOST_AUDIO_CHUNK_CYCLES) {
    return;
  }
  u64 const elapsed = now - pacer->field_start_cycle;
  u64 target;
  if (finish_field || elapsed >= pacer->field_cycles) {
    target = pacer->wanted;
  } else {
    target = (u64)pacer->wanted * elapsed / pacer->field_cycles;
  }
  if (target <= pacer->produced) {
    return;
  }
  u32 frames = (u32)(target - pacer->produced);
  machine_audio_advance(machine, frames);
  pacer->produced += frames;
  pacer->last_cycle = now;
}

static void host_audio_end(HostAudioPacer* pacer, Machine* machine) {
  if (pacer->wanted == 0) {
    return;
  }
  host_audio_step(pacer, machine, true);
  machine_audio_flush(machine);
}

SessionResult session_run(SessionConfig const& config) {
  CHECK(config.machine);
  CHECK(config.host.should_continue);
  Machine* machine = config.machine;
  DebugServer* debug = config.debug;
  HostFrontend const& host = config.host;

  Tty tty{};
  bool* sideload_pending_out = config.sideload_pending_out;
  SideloadState sideload{config.exe_data, config.sideload_pending};
  u64 boot_budget = SIDELOAD_BOOT_BUDGET;
  TagDump dump{config.tag_dump_path};
  u64 fields = 0;

  for (;;) {
    if (!host.should_continue(host.ctx)) {
      break;
    }
    HostAudioPacer audio{};
    host_audio_begin(&audio, host, machine);

    u64 frame_start = host.now_ns ? host.now_ns(host.ctx) : 0;

    // A listener with nothing attached costs one non-blocking poll per
    // field. It must never wait: the accept timeout is what turned a
    // leftover halt into 50 ms per field. Precise stepping also engages
    // when debug_server_requires_control is true (wait mode or an armed
    // entry breakpoint), even with no client attached.
    if (debug && !debug_server_has_client(debug)) {
      debug_server_poll_idle(debug);
    }

    for (;;) {
      if (!host.should_continue(host.ctx)) {
        return {true, fields};
      }
      bool attached = debug != nullptr && debug_server_has_client(debug);
      bool use_precise =
          config.precise || attached ||
          (debug != nullptr && debug_server_requires_control(debug));
      if (debug && use_precise && !debug_server_should_step(debug)) {
        continue;
      }
      u64 cycles = use_precise ? machine_step(machine)
                               : machine_run(machine,
                                             audio.wanted > 0
                                                 ? (u64)HOST_AUDIO_CHUNK_CYCLES
                                                 : SCHEDULED_RUN_CYCLES,
                                             host.stop_on_frame);
      if (attached) {
        debug_server_after_step(debug);
      }
      tty_poll_bios(&tty, &machine->cpu);
      if (host.flush_chunks) {
        flush_tty(&tty);
      }
      if (sideload_step(machine, &sideload, cycles, &boot_budget, debug,
                        config.break_at_entry) == SideloadStep::Failed) {
        return {false, fields};
      }
      if (sideload_pending_out && !sideload.pending) {
        *sideload_pending_out = false;
        sideload_pending_out = nullptr;
      }
      if (!use_precise) {
        ack_watch(machine, &sideload);
      }
      host_audio_step(&audio, machine, false);
      if (machine->gpu.frame_ready) {
        break;
      }
    }

    host_audio_end(&audio, machine);
    machine->gpu.frame_ready = false;
    fields++;
    flush_tty(&tty);
    maybe_dump_tags(machine, &dump);
    if (host.after_field) {
      host.after_field(host.ctx);
    }
    if (host.pace) {
      host.pace(host.ctx, frame_start + gpu_field_duration_ns(&machine->gpu));
    }
  }
  return {true, fields};
}
