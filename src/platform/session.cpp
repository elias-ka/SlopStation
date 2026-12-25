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
  std::fwrite(tty->data, 1, (size_t)tty->len, stdout);
  std::fflush(stdout);
  tty->len = 0;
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
    *boot_budget = 0;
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
  u32 field = 0;
  bool done = false;
};

static bool write_dump_file(char const* path, void const* data, size_t bytes) {
  FILE* f = std::fopen(path, "wb");
  if (!f) {
    return false;
  }
  std::fwrite(data, 1, bytes, f);
  std::fclose(f);
  return true;
}

static void maybe_dump_tags(Machine* machine, TagDump* dump) {
  if (dump->path.len == 0 || dump->done || !machine->gpu.tag_ready) {
    return;
  }
  dump->done = true;

  Arena* scratch = arena_create(8 << 20);
  DEFER({ arena_destroy(scratch); });
  Str tags_path = str_concat(scratch, dump->path, str_from_cstr(".tags"));
  Str vram_path = str_concat(scratch, dump->path, str_from_cstr(".vram"));
  char* tags_c = str_to_cstr(scratch, tags_path);
  char* vram_c = str_to_cstr(scratch, vram_path);

  size_t const bytes = sizeof(u16) * (size_t)GPU_VRAM_PIXELS;
  bool ok = write_dump_file(tags_c, machine->gpu.tag_snapshot, bytes);
  if (!write_dump_file(vram_c, machine->gpu.vram, bytes)) {
    ok = false;
  }

  GpuDisplayArea area = gpu_display_area(&machine->gpu);
  LOG_INFO(Host, "trace: field {} tags {} vram {} display {},{} {}x{}",
           machine->gpu.field_index, ok ? "written" : "failed",
           ok ? "written" : "failed", area.x, area.y, area.width, area.height);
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
  u64 const elapsed =
      now > pacer->field_start_cycle ? now - pacer->field_start_cycle : 0;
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
  Machine* machine = config.machine;
  DebugServer* debug = config.debug;
  HostFrontend const& host = config.host;

  Tty tty{};
  bool const sideload_started_pending = config.sideload_pending;
  SideloadState sideload{config.exe_data, config.sideload_pending};
  u64 boot_budget = SIDELOAD_BOOT_BUDGET;
  TagDump dump{config.tag_dump_path, config.tag_dump_field};
  u64 fields = 0;

  for (;;) {
    if (host.should_continue && !host.should_continue(host.ctx)) {
      break;
    }
    HostAudioPacer audio{};
    host_audio_begin(&audio, host, machine);

    u64 frame_start = host.now_ns ? host.now_ns(host.ctx) : 0;

    // A listener with nothing attached costs one non-blocking poll per
    // field. It must never wait: the accept timeout is what turned a
    // leftover halt into 50 ms per field. The precise path and the
    // per-instruction hooks only engage while a client is attached, so
    // `--debug-json` can stay open for a whole session without changing
    // emulation speed.
    if (debug && !debug_server_has_client(debug)) {
      debug_server_poll_idle(debug);
    }

    for (;;) {
      if (host.should_continue && !host.should_continue(host.ctx)) {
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
      if (sideload_started_pending && !sideload.pending &&
          config.sideload_pending_out) {
        *config.sideload_pending_out = false;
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
    if (host.pace && host.now_ns) {
      host.pace(host.ctx, frame_start + gpu_field_duration_ns(&machine->gpu));
    }
  }
  return {true, fields};
}
