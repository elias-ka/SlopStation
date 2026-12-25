#include "launch.h"

#include "bios_info.h"
#include "debug_server.h"
#include "fast_boot.h"
#include "gpu.h"
#include "log.h"
#include "machine.h"
#include "region.h"
#include "session.h"
#include "str_format.h"

#if SLOP_ENABLE_JIT
#include "jit.h"
#endif

#include <cstdio>

static bool launch_fail(Launch* launch, std::string_view message) {
  LOG_ERROR(Host, "{}", message);
  launch->error = str_clone(
      launch->persistent, Str{(char const*)message.data(), (iz)message.size()});
  return false;
}

static bool read_file_or_fail(Arena* persistent, Str path, Str* data,
                              char const* kind, Launch* launch) {
  if (!file_read(persistent, path, data)) {
    return launch_fail(launch,
                       std::format("could not read {}: {}", kind, path));
  }
  return true;
}

static bool load_bios(Arena* persistent, Str path, Str* bios_data,
                      Launch* launch) {
  if (!read_file_or_fail(persistent, path, bios_data, "BIOS", launch)) {
    return false;
  }
  if (bios_data->len != (iz)BUS_BIOS_SIZE) {
    return launch_fail(launch,
                       std::format("invalid BIOS size: expected {}, got {}",
                                   (iz)BUS_BIOS_SIZE, bios_data->len));
  }
  return true;
}

static bool read_exe(Arena* persistent, Str path, Str* exe_data,
                     Launch* launch) {
  return read_file_or_fail(persistent, path, exe_data, "EXE", launch);
}

// Returns the BIOS image to run: the original, or a patched copy when fast
// boot applies. Sets `*patched` when a copy was made.
static u8 const* apply_fast_boot_patch(Arena* persistent,
                                       Options const& options,
                                       bool disc_present, Str bios_data,
                                       bool* patched) {
  *patched = false;
  u8 const* original = (u8 const*)bios_data.data;
  if (!options.fast_boot || !disc_present || options.exe.len > 0 ||
      bios_data.len == 0) {
    return original;
  }
  KnownBios const* known = bios_identify(original, bios_data.len);
  if (!known) {
    LOG_WARNING(Host, "fast boot unavailable: unknown BIOS; using full boot");
    return original;
  }
  if (known->fast_boot == BiosFastBootType::None) {
    LOG_WARNING(Host, "fast boot unavailable for {}; using full boot",
                known->description);
    return original;
  }

  iz patch_offset = 0;
  char const* patch_kind = "shell routine";
  if (!fast_boot_find_shell_routine(original, bios_data.len, &patch_offset)) {
    patch_offset = FAST_BOOT_SHELL_ENTRY_OFFSET;
    patch_kind = "shell entry";
  }
  if (patch_offset + FAST_BOOT_STUB_SIZE > bios_data.len) {
    LOG_WARNING(Host,
                "fast boot unavailable for {}: patch out of range; "
                "using full boot",
                known->description);
    return original;
  }
  u8* patched_bios = push_array(persistent, u8, bios_data.len);
  mem_copy(patched_bios, bios_data.data, bios_data.len);
  fast_boot_patch_stub(patched_bios, bios_data.len, patch_offset);
  *patched = true;
  LOG_INFO(Host, "fast boot: {} type 1, patched {} at {:05x}",
           known->description, patch_kind, patch_offset);
  return patched_bios;
}

bool launch_prepare(Options const& options, LaunchHost const& host,
                    Launch* launch) {
  CHECK(launch);
  launch->persistent = arena_create(64 << 20);
  Arena* persistent = launch->persistent;

  Str bios_data;
  if (options.bios.len > 0 &&
      !load_bios(persistent, options.bios, &bios_data, launch)) {
    return false;
  }

  // Read the host EXE first: its header marker can name the console region.
  Str exe_data;
  if (options.exe.len > 0 &&
      !read_exe(persistent, options.exe, &exe_data, launch)) {
    return false;
  }

  // The BIOS names the console's region; it supplies the disc default so a
  // license-less image still reports the right one.
  ConsoleRegion bios_region =
      region_from_bios(bios_data, ConsoleRegion::America);
  if (options.cd.len > 0) {
    Str error;
    ConsoleRegion default_region =
        options.region_set ? options.region : bios_region;
    if (!disc_load(&launch->disc, options.cd, default_region, &error)) {
      return launch_fail(
          launch, std::format("could not load disc {}: {}", options.cd, error));
    }
    LOG_INFO(Host, "mounted disc: {}", options.cd);
  }

  // A disc without a BIOS has no shell to load it. Host PS-EXEs keep their
  // direct-load path, but a disc game needs the real boot sequence.
  if (options.exe.len == 0 && launch->disc.present && bios_data.len == 0) {
    return launch_fail(launch, "disc boot requires a BIOS image");
  }

  // Explicit selection, then the host program header, then the disc license,
  // then the BIOS version string.
  ConsoleRegion region =
      options.region_set
          ? options.region
          : (launch->disc.present ? launch->disc.region : bios_region);
  if (!options.region_set && options.exe.len > 0) {
    region = region_from_exe(exe_data, region);
  }
  LOG_INFO(Host, "console region: {}", region_name(region));

  bool fast_boot_patched = false;
  u8 const* machine_bios = apply_fast_boot_patch(
      persistent, options, launch->disc.present, bios_data, &fast_boot_patched);
  iz machine_bios_len = bios_data.len;

  MachineConfig config{
      .bios = machine_bios,
      .bios_len = machine_bios_len,
      .pad_input = host.pad_input,
      .pad_input_ctx = host.pad_input_ctx,
      .pad_output = host.pad_output,
      .pad_output_ctx = host.pad_output_ctx,
      .disc = launch->disc.present ? &launch->disc : nullptr,
      .region = region,
      .audio_sink = host.audio_sink,
      .trace_cd = options.trace_cd,
      .pad_present = {true, true},
      .card_present = {true, options.card1.len > 0},
      .card_path = {options.card0, options.card1},
      .fastmem = options.fastmem != FastmemMode::Off,
  };
  Machine* machine = machine_create(persistent, config);
  launch->machine = machine;
  if (options.fastmem == FastmemMode::On &&
      machine->bus.fastmem_base == nullptr) {
    LOG_WARNING(Host, "fastmem is not available; using the checked path");
  }
  machine->cache.enabled = !options.no_cache;

#if SLOP_ENABLE_JIT
  bool jit_supported = jit_host_supported();
  if (options.jit == JitMode::On && !jit_supported) {
    LOG_WARNING(Host,
                "JIT is not available on this host; using the interpreter");
  }
  if (jit_supported && options.trace_dev.len == 0 &&
      (options.jit == JitMode::On || options.jit == JitMode::Auto)) {
    machine->cache.jit = jit_create(persistent);
  }
#else
  if (options.jit == JitMode::On) {
    return launch_fail(
        launch,
        "this build has no JIT backend; rebuild with SLOPSTATION_BUILD_JIT=ON");
  }
#endif

  if (options.debug_server.len > 0) {
    DebugServerConfig debug_config{
        .address = options.debug_server,
        .wait = options.debug_wait,
        .break_at_entry = options.break_at_entry,
        .json = options.debug_json,
    };
    launch->debug = debug_server_create(persistent, machine, debug_config);
    if (!debug_server_start(launch->debug)) {
      return launch_fail(launch, "could not start the debug server");
    }
  }

  if (options.trace_gpu.len > 0) {
    char* path = str_to_cstr(persistent, options.trace_gpu);
    machine->gpu.trace_file = std::fopen(path, "w");
    if (!machine->gpu.trace_file) {
      return launch_fail(launch, std::format("could not open GPU trace: {}",
                                             options.trace_gpu));
    }
    // One tag per VRAM pixel, owned by the machine's persistent arena.
    machine->gpu.pixel_tags = push_array(persistent, u16, GPU_VRAM_PIXELS);
    machine->gpu.tag_snapshot = push_array(persistent, u16, GPU_VRAM_PIXELS);
    machine->gpu.trace_field = options.trace_field;
    LOG_INFO(Host, "GPU trace: {} (field {})", options.trace_gpu,
             options.trace_field);
  }

  // Device access trace. Assigned before the worker starts, so the device
  // callbacks and machine_run can read it without locking; closed after the
  // worker joins.
  if (options.trace_dev.len > 0) {
    char* path = str_to_cstr(persistent, options.trace_dev);
    if (!trace_dev_open(&launch->trace_dev, path, options.trace_field)) {
      return launch_fail(launch, std::format("could not open device trace: {}",
                                             options.trace_dev));
    }
    machine->trace_dev = &launch->trace_dev;
    LOG_INFO(Host, "device trace: {} (field {})", options.trace_dev,
             options.trace_field);
  }

  if (options.exe.len > 0) {
    launch->exe_data = exe_data;
    // A supplied BIOS boots first so the program starts with a kernel; the
    // EXE is loaded when the boot reaches the sideload hook.
    launch->sideload_pending = bios_data.len > 0;
    launch->sideload_boot = launch->sideload_pending;
    if (launch->sideload_pending) {
      LOG_INFO(Host, "EXE {} sideloads after BIOS boot", options.exe);
    } else {
      if (!session_apply_sideload(machine, exe_data, launch->debug,
                                  options.break_at_entry)) {
        return launch_fail(launch, "invalid PS-EXE");
      }
    }
    launch->title = path_stem(options.exe);
  } else if (launch->disc.present) {
    // No host EXE: let the BIOS read SYSTEM.CNF and load the disc executable
    // through the emulated CD-ROM. Fast boot skips the shell in the BIOS copy.
    LOG_INFO(Host, "disc boot: {}",
             fast_boot_patched ? "BIOS fast boot" : "BIOS shell");
    if (launch->debug && options.break_at_entry) {
      debug_server_arm_ram_entry(launch->debug);
    }
    launch->title = disc_title(&launch->disc);
  } else {
    LOG_INFO(Host, "loaded BIOS: {}", options.bios);
  }
  return true;
}

void launch_finish(Launch* launch) {
  if (!launch) {
    return;
  }
  if (launch->machine) {
    launch->machine->trace_dev = nullptr;
    if (launch->machine->gpu.trace_file) {
      std::fclose(launch->machine->gpu.trace_file);
      launch->machine->gpu.trace_file = nullptr;
    }
    machine_save_cards(launch->machine);
    machine_destroy(launch->machine);
  }
  trace_dev_close(&launch->trace_dev);
  debug_server_destroy(launch->debug);
  disc_unload(&launch->disc);
  arena_destroy(launch->persistent);
  *launch = Launch{};
}
