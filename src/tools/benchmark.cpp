#include "base.h"
#include "disc.h"
#include "execution_stats.h"
#include "fastmem_mode.h"
#include "gpu.h"
#include "gte.h"
#include "jit_mode.h"
#include "log.h"
#include "machine.h"
#include "parse.h"
#include "raster.h"
#include "sideload.h"
#include "str_format.h"
#include "tty.h"

#if SLOP_ENABLE_JIT
#include "jit.h"
#endif

#include <cstdio>
#include <print>
#include <string_view>

// A fixed headless workload for `platform/build-config`: load a self-contained
// PS-EXE, run a cycle budget, and report throughput. `both` runs the precise
// single-step path and the scheduled block path; `jit` adds the compiled
// backend; `all` runs precise, scheduled, and JIT on fresh machines.
enum class BenchPath {
  Precise,
  Scheduled,
  Both,
  ScheduledNoCache,
  Jit,
  JitGpu,
  JitCodegen,
  All,
  Game,
  Raster,
  Transfers,
  Gte,
  Spu,
};

struct Options {
  Str rom =
      str_from_cstr("roms/tests/PeterLemon-PSX/CPUTest/CPU/ADDU/CPUADDU.exe");
  bool rom_set = false;
  Str bios;
  Str cd;
  Str shot;
  Str press;
  u32 report = 0;
  u64 cycles = 8'000'000;
  u32 frames = 0;
  BenchPath path = BenchPath::Precise;
  JitMode jit = JitMode::Auto;
  FastmemMode fastmem = FastmemMode::Auto;
  bool profile = false;
  bool stats = false;
  bool trace = false;
  bool no_chain = false;
  bool trace_cd = false;
  bool tty = false;
  bool validate_scheduler = false;
};

static void usage(char const* program) {
  std::println("Usage: {} [--rom PATH] [--bios PATH] [--cd PATH] [--cycles N] "
               "[--frames N] "
               "[--path precise|scheduled|both|nocache|jit|all|game] "
               "[--jit off|on|auto] [--fastmem off|on|auto] [--profile] "
               "[--stats] [--trace]",
               program);
  std::println("  --rom PATH   self-contained PS-EXE workload");
  std::println("  --bios PATH  512 KiB BIOS image (game path boot)");
  std::println("  --cd PATH    disc image (game path boot)");
  std::println("  --shot PATH  write the final game frame as a PPM image");
  std::println(
      "  --press LIST press buttons at fields, e.g. start@3300,cross@3420");
  std::println("  --report N   print a speed bucket every N fields");
  std::println("  --cycles N   emulated-cycle budget (default {})", 8'000'000);
  std::println("  --frames N   field budget for the game path");
  std::println("  --path MODE  precise, scheduled, both, nocache, jit, all, "
               "game, raster, transfers, gte, spu, jit-gpu, or jit-codegen "
               "(default precise)");
  std::println(
      "  --jit MODE   host code generation for the jit path: off, on, or auto");
  std::println("  --fastmem MODE  guest memory window: off, on, or auto");
  std::println("  --no-chain   keep JIT blocks but return to the runner at "
               "each block end");
  std::println("  --trace-cd   log CD-ROM commands and responses");
  std::println("  --tty        print guest BIOS TTY output");
  std::println(
      "  --profile    report precise-path per-subsystem wall-time shares");
  std::println("  --stats      report JIT/block/precise/raster wall time and "
               "fetch-region cycles");
  std::println(
      "  --trace      use extended fall-through blocks with side exits");
  std::println("  --validate-scheduler  force full deadline/IRQ recomputation");
}

static bool parse_options(int argc, char** argv, Options* options) {
  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (arg == "--rom") {
      if (i + 1 >= argc) {
        std::println(stderr, "--rom requires a path");
        return false;
      }
      options->rom = str_from_cstr(argv[++i]);
      options->rom_set = true;
    } else if (arg == "--bios") {
      if (i + 1 >= argc) {
        std::println(stderr, "--bios requires a path");
        return false;
      }
      options->bios = str_from_cstr(argv[++i]);
    } else if (arg == "--cd") {
      if (i + 1 >= argc) {
        std::println(stderr, "--cd requires a path");
        return false;
      }
      options->cd = str_from_cstr(argv[++i]);
    } else if (arg == "--shot") {
      if (i + 1 >= argc) {
        std::println(stderr, "--shot requires a path");
        return false;
      }
      options->shot = str_from_cstr(argv[++i]);
    } else if (arg == "--press") {
      if (i + 1 >= argc) {
        std::println(stderr, "--press requires a button@frame list");
        return false;
      }
      options->press = str_from_cstr(argv[++i]);
    } else if (arg == "--report") {
      u64 report = 0;
      if (i + 1 >= argc || !parse_u64(str_from_cstr(argv[++i]), &report)) {
        std::println(stderr, "invalid --report value, expected a field count");
        return false;
      }
      options->report = (u32)report;
    } else if (arg == "--frames") {
      u64 frames = 0;
      if (i + 1 >= argc || !parse_u64(str_from_cstr(argv[++i]), &frames)) {
        std::println(stderr,
                     "invalid --frames value, expected a non-negative integer");
        return false;
      }
      options->frames = (u32)frames;
    } else if (arg == "--cycles") {
      if (i + 1 >= argc ||
          !parse_u64(str_from_cstr(argv[++i]), &options->cycles)) {
        std::println(stderr,
                     "invalid --cycles value, expected a non-negative integer");
        return false;
      }
    } else if (arg == "--path") {
      if (i + 1 >= argc) {
        std::println(stderr, "--path requires a mode");
        return false;
      }
      std::string_view mode = argv[++i];
      if (mode == "precise") {
        options->path = BenchPath::Precise;
      } else if (mode == "scheduled") {
        options->path = BenchPath::Scheduled;
      } else if (mode == "both") {
        options->path = BenchPath::Both;
      } else if (mode == "nocache") {
        options->path = BenchPath::ScheduledNoCache;
      } else if (mode == "jit") {
        options->path = BenchPath::Jit;
      } else if (mode == "jit-gpu") {
        options->path = BenchPath::JitGpu;
      } else if (mode == "jit-codegen") {
        options->path = BenchPath::JitCodegen;
      } else if (mode == "all") {
        options->path = BenchPath::All;
      } else if (mode == "game") {
        options->path = BenchPath::Game;
      } else if (mode == "raster") {
        options->path = BenchPath::Raster;
      } else if (mode == "transfers") {
        options->path = BenchPath::Transfers;
      } else if (mode == "gte") {
        options->path = BenchPath::Gte;
      } else if (mode == "spu") {
        options->path = BenchPath::Spu;
      } else {
        std::println(
            stderr,
            "invalid --path mode, expected precise, scheduled, both, nocache, "
            "jit, jit-gpu, jit-codegen, all, game, raster, transfers, gte, or "
            "spu");
        return false;
      }
    } else if (arg == "--profile") {
      options->profile = true;
    } else if (arg == "--stats") {
      options->stats = true;
    } else if (arg == "--trace") {
      options->trace = true;
    } else if (arg == "--no-chain") {
      options->no_chain = true;
    } else if (arg == "--trace-cd") {
      options->trace_cd = true;
    } else if (arg == "--tty") {
      options->tty = true;
    } else if (arg == "--validate-scheduler") {
      options->validate_scheduler = true;
    } else if (arg == "--jit") {
      if (i + 1 >= argc) {
        std::println(stderr, "--jit requires a mode (off, on, or auto)");
        return false;
      }
      std::string_view mode = argv[++i];
      if (mode == "off") {
        options->jit = JitMode::Off;
      } else if (mode == "on") {
        options->jit = JitMode::On;
      } else if (mode == "auto") {
        options->jit = JitMode::Auto;
      } else {
        std::println(stderr, "invalid --jit mode, expected off, on, or auto");
        return false;
      }
    } else if (arg == "--fastmem") {
      if (i + 1 >= argc) {
        std::println(stderr, "--fastmem requires a mode (off, on, or auto)");
        return false;
      }
      std::string_view mode = argv[++i];
      if (mode == "off") {
        options->fastmem = FastmemMode::Off;
      } else if (mode == "on") {
        options->fastmem = FastmemMode::On;
      } else if (mode == "auto") {
        options->fastmem = FastmemMode::Auto;
      } else {
        std::println(stderr,
                     "invalid --fastmem mode, expected off, on, or auto");
        return false;
      }
    } else if (arg == "--help" || arg == "-h") {
      usage(argv[0]);
      return false;
    } else {
      std::println(stderr, "unknown option: {}", arg);
      usage(argv[0]);
      return false;
    }
  }
  return true;
}

struct RunResult {
  u64 cycles;
  f64 seconds;
  u64 compiles;
  u64 patches;
  u64 fields;
  MachineProfile profile;
  ExecutionStats stats;
  GpuStats gpu_stats;
};

static bool load_workload(Str rom, bool fastmem, Machine** out_machine,
                          Arena** out_arena) {
  Arena* arena = arena_create(64 << 20);
  DCHECK(arena);
  bool keep = false;
  DEFER({
    if (!keep)
      arena_destroy(arena);
  });

  MachineConfig config{
      .fastmem = fastmem,
  };
  Machine* machine = machine_create(arena, config);
  Str data;
  if (!file_read(arena, rom, &data)) {
    std::println(stderr, "could not read ROM: {}", rom);
    return false;
  }

  SlopExe exe{};
  if (!slop_exe_load(machine, data, &exe)) {
    std::println(stderr, "invalid PS-EXE: {}", rom);
    return false;
  }

  *out_machine = machine;
  *out_arena = arena;
  keep = true;
  return true;
}

static bool run_precise(Str rom, u64 budget, bool profile, bool stats,
                        bool fastmem, RunResult* out) {
  Machine* machine = nullptr;
  Arena* arena = nullptr;
  if (!load_workload(rom, fastmem, &machine, &arena)) {
    return false;
  }
  DEFER({ arena_destroy(arena); });

  MachineProfile profile_data{};
  if (profile) {
    machine->profile = &profile_data;
  }
  ExecutionStats stats_data{};
  if (stats) {
    stats_data.now_ticks = machine_profile_now_ticks;
    stats_data.ticks_per_second = machine_profile_tsc_hz();
    machine->cache.stats = &stats_data;
    machine->gpu.stats = &stats_data;
  }

  u64 start_cycles = machine->cpu.cycles_total;
  u64 start_ns = machine_profile_now_ns();
  while (machine->cpu.cycles_total - start_cycles < budget) {
    machine_step(machine);
  }
  u64 end_ns = machine_profile_now_ns();

  out->cycles = machine->cpu.cycles_total - start_cycles;
  out->seconds = (f64)(end_ns - start_ns) / 1'000'000'000.0;
  out->profile = profile_data;
  out->stats = stats_data;
  out->gpu_stats = machine->gpu.gpu_stats;
  return true;
}

static bool run_scheduled(Str rom, u64 budget, bool use_cache, bool use_jit,
                          JitMode jit_mode, bool fastmem, bool stats,
                          bool validate, RunResult* out) {
  Machine* machine = nullptr;
  Arena* arena = nullptr;
  if (!load_workload(rom, fastmem, &machine, &arena)) {
    return false;
  }
  DEFER({ arena_destroy(arena); });
  machine->cache.enabled = use_cache;
  machine->scheduler_validate = validate;
  ExecutionStats stats_data{};
  if (stats) {
    stats_data.now_ticks = machine_profile_now_ticks;
    stats_data.ticks_per_second = machine_profile_tsc_hz();
    machine->cache.stats = &stats_data;
    machine->gpu.stats = &stats_data;
  }

  if (use_jit && jit_mode == JitMode::Off) {
    std::println(stderr, "the jit path requires --jit on or auto");
    return false;
  }
  if (use_jit) {
#if SLOP_ENABLE_JIT
    if (!jit_host_supported()) {
      std::println(stderr, "JIT is not available on this host");
      return false;
    }
    machine->cache.jit = jit_create(machine->persistent);
    if (machine->cache.jit == nullptr) {
      std::println(stderr, "could not create the JIT backend");
      return false;
    }
#else
    std::println(stderr, "this build has no JIT backend");
    return false;
#endif
  }

  u64 start_cycles = machine->cpu.cycles_total;
  u64 start_ns = machine_profile_now_ns();
  while (machine->cpu.cycles_total - start_cycles < budget) {
    u64 remaining = budget - (machine->cpu.cycles_total - start_cycles);
    machine_run(machine, remaining, false);
    // Observation PCs stop the run before executing; acknowledge them so
    // the next run advances without resetting the device cursors.
    if (machine_watch_contains(machine, machine->cpu.pc)) {
      machine_ack_watch(machine);
    }
  }
  u64 end_ns = machine_profile_now_ns();

  out->cycles = machine->cpu.cycles_total - start_cycles;
  out->seconds = (f64)(end_ns - start_ns) / 1'000'000'000.0;
  out->compiles = 0;
  out->patches = 0;
#if SLOP_ENABLE_JIT
  if (use_jit && machine->cache.jit != nullptr) {
    out->compiles = jit_compile_count(machine->cache.jit);
    out->patches = jit_patch_count(machine->cache.jit);
  }
#endif
  out->profile = {};
  out->stats = stats_data;
  out->gpu_stats = machine->gpu.gpu_stats;
  return true;
}

// Scripted controller input for the game path. Each entry holds a button for
// eight fields, long enough for every game loop to sample it at least once.
struct GamePress {
  u32 frame;
  u16 buttons;
};

struct GameInput {
  GamePress entries[32];
  u32 count;
  u32 frame;
};

static bool parse_pad_button(Str name, u16* out) {
  struct NamedButton {
    char const* name;
    u16 bit;
  };
  static NamedButton const BUTTONS[] = {
      {"select", PAD_BUTTON_SELECT},
      {"start", PAD_BUTTON_START},
      {"up", PAD_BUTTON_UP},
      {"right", PAD_BUTTON_RIGHT},
      {"down", PAD_BUTTON_DOWN},
      {"left", PAD_BUTTON_LEFT},
      {"l2", PAD_BUTTON_L2},
      {"r2", PAD_BUTTON_R2},
      {"l1", PAD_BUTTON_L1},
      {"r1", PAD_BUTTON_R1},
      {"triangle", PAD_BUTTON_TRIANGLE},
      {"circle", PAD_BUTTON_CIRCLE},
      {"cross", PAD_BUTTON_CROSS},
      {"square", PAD_BUTTON_SQUARE},
  };
  for (iz i = 0; i < countof(BUTTONS); i++) {
    if (str_equal_fold(name, str_from_cstr(BUTTONS[i].name))) {
      *out = BUTTONS[i].bit;
      return true;
    }
  }
  return false;
}

static bool parse_game_presses(Str text, GameInput* input) {
  iz pos = 0;
  while (pos < text.len) {
    iz comma = pos;
    while (comma < text.len && text.data[comma] != ',') {
      comma++;
    }
    Str item{text.data + pos, comma - pos};
    iz at = 0;
    while (at < item.len && item.data[at] != '@') {
      at++;
    }
    if (at == 0 || at >= item.len ||
        input->count >= (u32)countof(input->entries)) {
      return false;
    }
    Str button{item.data, at};
    Str frame_text{item.data + at + 1, item.len - at - 1};
    u64 frame = 0;
    u16 bits = 0;
    if (!parse_pad_button(str_trim(button), &bits) ||
        !parse_u64(str_trim(frame_text), &frame)) {
      return false;
    }
    input->entries[input->count++] = {(u32)frame, bits};
    pos = comma + 1;
  }
  return true;
}

static PadState game_pad_input(void* ctx, u32 port) {
  PadState state{};
  if (port != 0) {
    return state;
  }
  GameInput* input = (GameInput*)ctx;
  for (u32 i = 0; i < input->count; i++) {
    GamePress const& press = input->entries[i];
    if (input->frame >= press.frame && input->frame < press.frame + 8) {
      state.buttons &= (u16)~press.buttons;
    }
  }
  return state;
}

// Full-machine field loop: boot a BIOS and/or disc or sideload a PS-EXE, then
// run until `options.frames` fields have been presented. Reports wall-clock
// milliseconds per field, which is the number that decides whether a game runs
// at its 60 Hz target.
static bool run_game(Options const& options, RunResult* out) {
  Arena* arena = arena_create(256 << 20);
  DCHECK(arena);
  bool keep = false;
  DEFER({
    if (!keep)
      arena_destroy(arena);
  });

  Disc disc{};
  bool disc_loaded = false;
  if (options.cd.len > 0) {
    Str error;
    if (!disc_load(&disc, options.cd, ConsoleRegion::America, &error)) {
      std::println(stderr, "could not load disc: {}", error);
      return false;
    }
    disc_loaded = true;
  }
  DEFER({
    if (disc_loaded)
      disc_unload(&disc);
  });

  Str bios_data;
  if (options.bios.len > 0) {
    if (!file_read(arena, options.bios, &bios_data) ||
        bios_data.len != (iz)BUS_BIOS_SIZE) {
      std::println(stderr, "could not read a 512 KiB BIOS: {}", options.bios);
      return false;
    }
  }

  Str exe_data;
  if (options.rom_set) {
    if (!file_read(arena, options.rom, &exe_data)) {
      std::println(stderr, "could not read EXE: {}", options.rom);
      return false;
    }
  }
  if (exe_data.len == 0 && !disc_loaded) {
    std::println(stderr, "the game path needs --rom, --cd, or both");
    return false;
  }

  GameInput input{};
  if (options.press.len > 0 && !parse_game_presses(options.press, &input)) {
    std::println(stderr, "invalid --press list: {}", options.press);
    return false;
  }

  MachineConfig config{
      .bios = (u8 const*)bios_data.data,
      .bios_len = bios_data.len,
      .pad_input = game_pad_input,
      .pad_input_ctx = &input,
      .disc = disc_loaded ? &disc : nullptr,
      .region = disc_loaded ? disc.region : ConsoleRegion::America,
      .trace_cd = options.trace_cd,
      .fastmem = options.fastmem != FastmemMode::Off,
  };
  Machine* machine = machine_create(arena, config);
  machine->cache.enabled = true;
  machine->cache.trace = options.trace;
  machine->cache.no_chain = options.no_chain;
  machine->scheduler_validate = options.validate_scheduler;
  MachineProfile profile_data{};
  if (options.profile) {
    machine->profile = &profile_data;
  }
  ExecutionStats stats_data{};
  if (options.stats) {
    stats_data.now_ticks = machine_profile_now_ticks;
    stats_data.ticks_per_second = machine_profile_tsc_hz();
    machine->cache.stats = &stats_data;
    machine->gpu.stats = &stats_data;
  }

  if (options.jit == JitMode::On || options.jit == JitMode::Auto) {
#if SLOP_ENABLE_JIT
    if (!jit_host_supported()) {
      std::println(stderr, "JIT is not available on this host");
      return false;
    }
    machine->cache.jit = jit_create(machine->persistent);
    if (machine->cache.jit == nullptr) {
      std::println(stderr, "could not create the JIT backend");
      return false;
    }
#endif
  }

  bool sideload_pending = exe_data.len > 0 && bios_data.len > 0;
  if (exe_data.len > 0 && !sideload_pending) {
    SlopExe exe{};
    if (!slop_exe_load(machine, exe_data, &exe)) {
      std::println(stderr, "invalid PS-EXE: {}", options.rom);
      return false;
    }
  }

  u64 const boot_budget = SIDELOAD_BOOT_BUDGET;
  u64 boot_remain = boot_budget;
  u32 fields = 0;
  u64 const start_cycles = machine->cpu.cycles_total;
  u64 const start_ns = machine_profile_now_ns();
  u64 bucket_start_ns = start_ns;
  u64 bucket_start_cycles = start_cycles;
  u32 bucket_start_fields = 0;
  Tty tty{};

  while (fields < options.frames) {
    input.frame = fields;
    u64 before = machine->cpu.cycles_total;
    machine_run(machine, 4'000'000, true);
    bool at_hook = sideload_at_hook(machine->cpu.pc);

    tty_poll_bios(&tty, &machine->cpu);
    if (options.tty && tty.len > 0) {
      std::fwrite(tty.data, 1, (size_t)tty.len, stdout);
      std::fflush(stdout);
      tty.len = 0;
    }

    if (machine_watch_contains(machine, machine->cpu.pc)) {
      if (at_hook && sideload_pending) {
        SlopExe exe{};
        if (!slop_exe_load(machine, exe_data, &exe)) {
          std::println(stderr, "invalid PS-EXE: {}", options.rom);
          return false;
        }
        sideload_pending = false;
      }
      machine_ack_watch(machine);
    }
    if (sideload_pending) {
      u64 used = machine->cpu.cycles_total - before;
      if (used >= boot_remain) {
        std::println(
            stderr,
            "BIOS did not reach the sideload hook (pc {:08x}, current {:08x}, "
            "cycles {})",
            machine->cpu.pc, machine->cpu.current_pc,
            machine->cpu.cycles_total);
        return false;
      }
      boot_remain -= used;
    }

    if (machine->gpu.frame_ready) {
      machine->gpu.frame_ready = false;
      fields++;
    }

    if (options.report > 0 && fields - bucket_start_fields >= options.report) {
      u64 now = machine_profile_now_ns();
      u64 delta_fields = fields - bucket_start_fields;
      f64 delta_s = (f64)(now - bucket_start_ns) / 1'000'000'000.0;
      f64 delta_cycles = (f64)(machine->cpu.cycles_total - bucket_start_cycles);
      std::println(
          "fields {:5}: {:.2f} ms/field  {:.1f} fields/s  {:.0f} cycles/s",
          fields, delta_s * 1000.0 / (f64)delta_fields,
          (f64)delta_fields / delta_s, delta_cycles / delta_s);
      bucket_start_ns = now;
      bucket_start_cycles = machine->cpu.cycles_total;
      bucket_start_fields = fields;
    }
  }

  u64 end_ns = machine_profile_now_ns();
  out->fields = fields;
  out->cycles = machine->cpu.cycles_total - start_cycles;
  out->seconds = (f64)(end_ns - start_ns) / 1'000'000'000.0;
  out->compiles = 0;
  out->patches = 0;
#if SLOP_ENABLE_JIT
  if (machine->cache.jit != nullptr) {
    out->compiles = jit_compile_count(machine->cache.jit);
    out->patches = jit_patch_count(machine->cache.jit);
  }
#endif
  out->profile = profile_data;
  out->stats = stats_data;
  out->gpu_stats = machine->gpu.gpu_stats;

  if (options.shot.len > 0) {
    Arena* scratch = arena_create(8 << 20);
    GpuDisplayArea area = gpu_display_area(&machine->gpu);
    u32* row = push_array(scratch, u32, area.width > 0 ? area.width : 1);
    char* path = str_to_cstr(scratch, options.shot);
    if (FILE* file = std::fopen(path, "wb")) {
      std::fprintf(file, "P6\n%u %u\n255\n", area.width, area.height);
      for (u32 y = 0; y < area.height; y++) {
        gpu_display_row(&machine->gpu, area, y, row);
        for (u32 x = 0; x < area.width; x++) {
          u8 rgb[3] = {(u8)((row[x] >> 16) & 0xFF), (u8)((row[x] >> 8) & 0xFF),
                       (u8)(row[x] & 0xFF)};
          std::fwrite(rgb, 1, 3, file);
        }
      }
      std::fclose(file);
      std::println("shot:      {} {}x{} (pc {:08x})", options.shot, area.width,
                   area.height, machine->cpu.pc);
    }
    arena_destroy(scratch);
  }

  machine_destroy(machine);
  keep = true;
  return true;
}

static void print_profile(MachineProfile const& profile, f64 seconds,
                          u64 fields = 0) {
  u64 sync_ns = profile.sync_gpu_ns + profile.sync_cd_ns + profile.sync_spu_ns +
                profile.sync_irq_ns;
  u64 total = profile.cpu_ns + profile.gpu_ns + profile.timer_ns +
              profile.dma_ns + profile.spu_ns + profile.device_ns + sync_ns;
  if (total == 0) {
    return;
  }
  std::println("profile ({} ns wall):", (u64)(seconds * 1'000'000'000.0));
  std::println("  cpu      {:5.1f}%  {} ms",
               100.0 * (f64)profile.cpu_ns / (f64)total,
               profile.cpu_ns / 1'000'000);
  std::println("  gpu      {:5.1f}%  {} ms",
               100.0 * (f64)profile.gpu_ns / (f64)total,
               profile.gpu_ns / 1'000'000);
  std::println("  slow     {:5.1f}%  {} ms",
               100.0 * (f64)profile.timer_ns / (f64)total,
               profile.timer_ns / 1'000'000);
  std::println("  dma      {:5.1f}%  {} ms",
               100.0 * (f64)profile.dma_ns / (f64)total,
               profile.dma_ns / 1'000'000);
  std::println("  spu      {:5.1f}%  {} ms",
               100.0 * (f64)profile.spu_ns / (f64)total,
               profile.spu_ns / 1'000'000);
  std::println("  sync     {:5.1f}%  {} ms", 100.0 * (f64)sync_ns / (f64)total,
               sync_ns / 1'000'000);
  std::println("  other    {:5.1f}%  {} ms",
               100.0 * (f64)profile.device_ns / (f64)total,
               profile.device_ns / 1'000'000);
  std::println("    gpu {} us  cd {} us  spu {} us  irq {} us",
               profile.sync_gpu_ns / 1000, profile.sync_cd_ns / 1000,
               profile.sync_spu_ns / 1000, profile.sync_irq_ns / 1000);
  std::println("    slow: timer {} ms  sio {} ms  cd {} ms",
               profile.slow_timer_ns / 1'000'000,
               profile.slow_sio_ns / 1'000'000, profile.slow_cd_ns / 1'000'000);
  std::println("  services {}  ({:.1f} ns/sync)", profile.services,
               profile.services ? (f64)sync_ns / (f64)profile.services : 0.0);
  if (fields != 0) {
    std::println("  services/field {:.1f}", (f64)profile.services / (f64)fields);
  }
  std::println("  deadlines: gpu {} timer {} sio0 {} cd {} dma {} spu {} "
               "mdec {} trace {}",
               profile.service_gpu, profile.service_timers,
               profile.service_sio0, profile.service_cdrom,
               profile.service_dma, profile.service_spu,
               profile.service_mdec, profile.service_trace);
}

static void print_stats(ExecutionStats const& stats) {
  u64 const tps = stats.ticks_per_second != 0 ? stats.ticks_per_second : 1;
  auto ms = [tps](u64 ticks) { return (f64)ticks * 1000.0 / (f64)tps; };
  auto rate = [tps](u64 cycles, u64 ticks) {
    return ticks != 0 ? (f64)cycles * (f64)tps / (f64)ticks : 0.0;
  };

  u64 cpu_ticks = stats.jit_ticks + stats.block_ticks + stats.precise_ticks +
                  stats.scheduler_ticks;
  u64 total = cpu_ticks + stats.raster_ticks;
  if (total == 0) {
    return;
  }
  auto pct = [total](u64 value) { return 100.0 * (f64)value / (f64)total; };

  std::println("execution stats ({:.1f} ms attributed):", ms(total));
  std::println("  jit      {:6.1f}%  {:8.1f} ms  {:10} cycles  {:.0f} cycles/s",
               pct(stats.jit_ticks), ms(stats.jit_ticks), stats.jit_cycles,
               rate(stats.jit_cycles, stats.jit_ticks));
  std::println("  block    {:6.1f}%  {:8.1f} ms  {:10} cycles  {:.0f} cycles/s",
               pct(stats.block_ticks), ms(stats.block_ticks),
               stats.block_cycles, rate(stats.block_cycles, stats.block_ticks));
  std::println("  precise  {:6.1f}%  {:8.1f} ms  {:10} cycles  {:.0f} cycles/s",
               pct(stats.precise_ticks), ms(stats.precise_ticks),
               stats.precise_cycles,
               rate(stats.precise_cycles, stats.precise_ticks));
  std::println("  sched    {:6.1f}%  {:8.1f} ms", pct(stats.scheduler_ticks),
               ms(stats.scheduler_ticks));
  std::println("  raster   {:6.1f}%  {:8.1f} ms", pct(stats.raster_ticks),
               ms(stats.raster_ticks));

  u64 region = stats.ram_cycles + stats.bios_cycles + stats.low_ram_cycles +
               stats.scratch_cycles + stats.other_cycles;
  if (region != 0) {
    std::println(
        "  regions: ram {} ({:.1f}%)  bios {} ({:.1f}%)  low-ram {} ({:.1f}%)  "
        "scratch {} ({:.1f}%)  other {} ({:.1f}%)",
        stats.ram_cycles, 100.0 * (f64)stats.ram_cycles / (f64)region,
        stats.bios_cycles, 100.0 * (f64)stats.bios_cycles / (f64)region,
        stats.low_ram_cycles, 100.0 * (f64)stats.low_ram_cycles / (f64)region,
        stats.scratch_cycles, 100.0 * (f64)stats.scratch_cycles / (f64)region,
        stats.other_cycles, 100.0 * (f64)stats.other_cycles / (f64)region);
  }

  u64 core_ticks = stats.jit_ticks + stats.block_ticks + stats.precise_ticks;
  u64 core_cycles =
      stats.jit_cycles + stats.block_cycles + stats.precise_cycles;
  std::println("  execution core: {} cycles / {:.1f} ms = {:.0f} cycles/s",
               core_cycles, ms(core_ticks), rate(core_cycles, core_ticks));
}

static void print_gpu_stats(GpuStats const& stats) {
  std::println("gpu work:");
  std::println("  command words {}  data words {}  primitives {}",
               stats.command_words, stats.data_words, stats.primitives);
  std::println(
      "  upload {} px  fill {} px  copy {} px  read {} px  display {} px",
      stats.upload_pixels, stats.fill_pixels, stats.copy_pixels,
      stats.read_pixels, stats.display_pixels);
}

static void print_run_stats(ExecutionStats const& stats, GpuStats const& gpu) {
  print_stats(stats);
  print_gpu_stats(gpu);
}

// Synthetic GTE workload. It calls the public command and register entry
// points directly so the arithmetic paths can be compared before and after the
// GTE changes without CPU/JIT or game variance.
static bool run_gte() {
  Arena* arena = arena_create(8 << 20);
  DCHECK(arena);
  DEFER({ arena_destroy(arena); });

  Gte* gte = push_struct(arena, Gte);
  auto setup = [](Gte* g) {
    gte_reset(g);
    GteVertex const verts[3] = {
        {120, -80, 900}, {-50, 40, 700}, {10, 20, 1200}};
    for (u32 i = 0; i < 3; i++) {
      g->v[i] = verts[i];
    }
    g->rgbc.value = 0x3C80A0C0u;
    g->otz = 0x400;
    g->ir[0] = 0x800;
    g->ir[1] = 0x200;
    g->ir[2] = 0x200;
    g->ir[3] = 0x200;
    g->h = 0x200;
    g->dqa = -64;
    g->dqb = 0;
    g->ofx = 0x000A0000u;
    g->ofy = 0x00078000u;
    g->tr[0] = 10;
    g->tr[1] = -20;
    g->tr[2] = 300;
    g->bk[0] = 20;
    g->bk[1] = 30;
    g->bk[2] = 40;
    g->fc[0] = 100;
    g->fc[1] = 80;
    g->fc[2] = 60;
    s16 const rotation[9] = {0x1000, 0, 0, 0, 0x1000, 0, 0, 0x1000};
    s16 const light[9] = {0x0800, 0, 0, 0, 0x0800, 0, 0, 0x0800};
    for (u32 i = 0; i < 9; i++) {
      g->rt[i >> 1][i & 1] = rotation[i];
      g->l[i >> 1][i & 1] = light[i];
      g->lr[i >> 1][i & 1] = light[i];
    }
    g->zsf3 = 85;
    g->zsf4 = 64;
  };
  setup(gte);

  auto measure = [](u32 trials, auto&& work) {
    f64 best = 1e9;
    for (u32 trial = 0; trial < trials; trial++) {
      u64 start = machine_profile_now_ns();
      work();
      f64 seconds = (f64)(machine_profile_now_ns() - start) / 1'000'000'000.0;
      if (seconds < best) {
        best = seconds;
      }
    }
    return best;
  };

  u64 checksum = 0;
  constexpr u32 ITERATIONS = 2'000'000;
  struct Case {
    char const* name;
    u32 command;
  };
  Case const cases[] = {
      {"rtps", 0x4A080001u},  {"rtpt", 0x4A080030u},  {"nclip", 0x4A000006u},
      {"avsz3", 0x4A00002Du}, {"mvmva", 0x4A080012u}, {"ncs", 0x4A08041Eu},
      {"ncds", 0x4A080413u},  {"ncdt", 0x4A080416u},  {"ncct", 0x4A08043Fu},
  };
  for (Case const& item : cases) {
    f64 seconds = measure(5, [&] {
      for (u32 i = 0; i < ITERATIONS; i++) {
        gte_execute(gte, item.command);
        checksum += (u64)(u32)gte->mac[0] + (u64)gte->flag;
      }
    });
    std::println("gte {:>12}: {:.3f} s  {:8.1f} Mcommands/s", item.name,
                 seconds, (f64)ITERATIONS / seconds / 1'000'000.0);
  }

  u32 const mix[] = {0x4A080030u, 0x4A080030u, 0x4A000006u, 0x4A00002Du,
                     0x4A080416u};
  f64 seconds = measure(5, [&] {
    for (u32 i = 0; i < ITERATIONS; i++) {
      gte_execute(gte, mix[i % countof(mix)]);
      checksum += (u64)(u32)gte->mac[0] + (u64)gte->flag;
    }
  });
  std::println("gte {:>12}: {:.3f} s  {:8.1f} Mcommands/s", "game mix", seconds,
               (f64)ITERATIONS / seconds / 1'000'000.0);
  std::println("gte checksum: {:016x}", checksum);
  return true;
}

// Synthetic GPU device workload. It drives the public GP0/GPUREAD path so the
// upload, fill, copy, and readback costs can be compared before and after the
// host-path changes. The workload does not depend on a game or a GPU device.
static bool run_transfers() {
  Arena* arena = arena_create(16 << 20);
  DCHECK(arena);
  DEFER({ arena_destroy(arena); });

  u16* vram = push_array(arena, u16, GPU_VRAM_PIXELS);
  Gpu* gpu = push_struct(arena, Gpu);
  gpu_init(gpu, vram);

  auto measure = [](u32 trials, auto&& work) {
    f64 best = 1e9;
    for (u32 trial = 0; trial < trials; trial++) {
      u64 start = machine_profile_now_ns();
      work();
      f64 seconds = (f64)(machine_profile_now_ns() - start) / 1'000'000'000.0;
      if (seconds < best) {
        best = seconds;
      }
    }
    return best;
  };

  constexpr u32 TRANSFER_WORDS = GPU_VRAM_PIXELS / 2;
  constexpr u32 TRANSFER_PIXELS = GPU_VRAM_PIXELS;

  auto start_upload = [](Gpu* g) {
    gpu_write(g, 0, 0xA0000000u, 4);
    gpu_write(g, 0, 0, 4);
    gpu_write(g, 0, 0, 4);
  };
  auto fill_rect = [](Gpu* g, u32 x, u32 y, u32 w, u32 h) {
    gpu_write(g, 0, 0x0200001Fu, 4);
    gpu_write(g, 0, (y << 16) | x, 4);
    gpu_write(g, 0, (h << 16) | w, 4);
  };
  auto copy_rect = [](Gpu* g, u32 sx, u32 sy, u32 dx, u32 dy, u32 w, u32 h) {
    gpu_write(g, 0, 0x80000000u, 4);
    gpu_write(g, 0, (sy << 16) | sx, 4);
    gpu_write(g, 0, (dy << 16) | dx, 4);
    gpu_write(g, 0, (h << 16) | w, 4);
  };
  auto start_read = [](Gpu* g) {
    gpu_write(g, 0, 0xC0000000u, 4);
    gpu_write(g, 0, 0, 4);
    gpu_write(g, 0, 0, 4);
  };

  f64 seconds = measure(9, [&] {
    start_upload(gpu);
    for (u32 i = 0; i < TRANSFER_WORDS; i++) {
      gpu_write(gpu, 0, 0x12345678u, 4);
    }
  });
  std::println("transfer {:>16}: {:.3f} s  {:8.1f} Mwords/s  {:8.1f} Mpixels/s",
               "1 MB upload", seconds,
               (f64)TRANSFER_WORDS / seconds / 1'000'000.0,
               (f64)TRANSFER_PIXELS / seconds / 1'000'000.0);

  auto start_upload_direct = [](Gpu* g) {
    gpu_gp0_write(g, 0xA0000000u);
    gpu_gp0_write(g, 0);
    gpu_gp0_write(g, 0);
  };
  seconds = measure(9, [&] {
    start_upload_direct(gpu);
    for (u32 i = 0; i < TRANSFER_WORDS; i++) {
      gpu_gp0_write(gpu, 0x12345678u);
    }
  });
  std::println("transfer {:>16}: {:.3f} s  {:8.1f} Mwords/s  {:8.1f} Mpixels/s",
               "direct GP0 upload", seconds,
               (f64)TRANSFER_WORDS / seconds / 1'000'000.0,
               (f64)TRANSFER_PIXELS / seconds / 1'000'000.0);

  u32* upload_src = push_array(arena, u32, TRANSFER_WORDS);
  for (u32 i = 0; i < TRANSFER_WORDS; i++) {
    upload_src[i] = 0x12345678u;
  }
  seconds = measure(9, [&] {
    start_upload_direct(gpu);
    gpu_gp0_write_words(gpu, upload_src, (iz)TRANSFER_WORDS);
  });
  std::println("transfer {:>16}: {:.3f} s  {:8.1f} Mwords/s  {:8.1f} Mpixels/s",
               "bulk GP0 upload", seconds,
               (f64)TRANSFER_WORDS / seconds / 1'000'000.0,
               (f64)TRANSFER_PIXELS / seconds / 1'000'000.0);
  bool const bulk_ok =
      gpu->vram[0] == 0x5678u && gpu->vram[GPU_VRAM_PIXELS - 1] == 0x1234u;
  std::println("transfer bulk upload: {}", bulk_ok ? "ok" : "FAIL");
  if (!bulk_ok) {
    return false;
  }

  seconds = measure(31, [&] {
    fill_rect(gpu, 0, 0, 512, 256);
    fill_rect(gpu, 512, 0, 512, 256);
    fill_rect(gpu, 0, 256, 512, 256);
    fill_rect(gpu, 512, 256, 512, 256);
  });
  std::println("transfer {:>16}: {:.3f} s  {:8.1f} Mpixels/s", "vram fill",
               seconds, (f64)TRANSFER_PIXELS / seconds / 1'000'000.0);

  seconds = measure(101, [&] { copy_rect(gpu, 0, 0, 0, 256, 512, 256); });
  std::println("transfer {:>16}: {:.3f} s  {:8.1f} Mpixels/s", "disjoint copy",
               seconds, (f64)(512 * 256) / seconds / 1'000'000.0);
  bool copy_ok = gpu->vram[(iz)256 * GPU_VRAM_WIDTH] == gpu->vram[0] &&
                 gpu->vram[(iz)256 * GPU_VRAM_WIDTH + 511] == gpu->vram[511] &&
                 gpu->vram[(iz)511 * GPU_VRAM_WIDTH] ==
                     gpu->vram[(iz)255 * GPU_VRAM_WIDTH];

  gpu_write(gpu, 0, 0xE6000001u, 4);
  seconds = measure(101, [&] { copy_rect(gpu, 0, 256, 0, 0, 512, 256); });
  gpu_write(gpu, 0, 0xE6000000u, 4);
  std::println("transfer {:>16}: {:.3f} s  {:8.1f} Mpixels/s", "masked copy",
               seconds, (f64)(512 * 256) / seconds / 1'000'000.0);
  bool mask_ok = (gpu->vram[0] & 0x8000) != 0 &&
                 (gpu->vram[(iz)255 * GPU_VRAM_WIDTH + 511] & 0x8000) != 0;
  std::println("transfer copy checks: {}  mask: {}", copy_ok ? "ok" : "FAIL",
               mask_ok ? "ok" : "FAIL");
  if (!copy_ok || !mask_ok) {
    return false;
  }

  u32 checksum = 0;
  seconds = measure(15, [&] {
    start_read(gpu);
    for (u32 i = 0; i < TRANSFER_WORDS; i++) {
      checksum += gpu_read(gpu, 0, 4);
    }
  });
  std::println("transfer {:>16}: {:.3f} s  {:8.1f} Mwords/s  {:8.1f} Mpixels/s",
               "vram readback", seconds,
               (f64)TRANSFER_WORDS / seconds / 1'000'000.0,
               (f64)TRANSFER_PIXELS / seconds / 1'000'000.0);
  std::println("transfer checksum: {:08x}", checksum);

  // Odd-width upload: a 3x2 image puts the second halfword of the second word
  // at the start of the next row, so it is held until the following word.
  // The first check exercises the hold-and-flush path; the second ends the
  // transfer with GP1(01) and checks that the held halfword is written.
  auto upload_rect = [](Gpu* g, u32 x, u32 y, u32 w, u32 h) {
    gpu_write(g, 0, 0xA0000000u, 4);
    gpu_write(g, 0, (y << 16) | x, 4);
    gpu_write(g, 0, (h << 16) | w, 4);
  };
  auto check_straddle = [](Gpu* g) {
    u16 const* row0 = g->vram + (iz)16 * GPU_VRAM_WIDTH + 16;
    u16 const* row1 = row0 + GPU_VRAM_WIDTH;
    return row0[0] == 0x1111 && row0[1] == 0x2222 && row0[2] == 0x3333 &&
           row1[0] == 0x4444 && row1[1] == 0x5555 && row1[2] == 0x6666;
  };

  upload_rect(gpu, 16, 16, 3, 2);
  gpu_write(gpu, 0, 0x22221111u, 4);
  gpu_write(gpu, 0, 0x44443333u, 4);
  gpu_write(gpu, 0, 0x66665555u, 4);
  bool straddle_ok = check_straddle(gpu);

  upload_rect(gpu, 16, 20, 3, 2);
  gpu_write(gpu, 0, 0x22221111u, 4);
  gpu_write(gpu, 0, 0x44443333u, 4);
  gpu_write(gpu, 4, 0x01000000u,
            4); // GP1(01) ends the upload and flushes the hold
  bool flush_ok = gpu->vram[(iz)21 * GPU_VRAM_WIDTH + 16] == 0x4444;
  std::println("transfer upload straddle: {}  flush: {}",
               straddle_ok ? "ok" : "FAIL", flush_ok ? "ok" : "FAIL");
  if (!straddle_ok || !flush_ok) {
    return false;
  }

  // GPUSTAT is derived from live state now. Check the transitions the
  // JaCzekanski gpustat test covers: idle, a pending command, an active
  // upload, an active readback, and DMA direction 1/2/3 DREQ.
  auto gpustat = [](Gpu* g) { return gpu_read(g, 4, 4); };
  bool stat_ok = true;
  u32 s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 26)) != 0 && (s & (1u << 28)) != 0 &&
            (s & (1u << 27)) == 0 && (s & (1u << 25)) == 0;

  gpu_write(gpu, 0, 0xA0000000u, 4); // upload header, two parameters pending
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 26)) == 0 && (s & (1u << 28)) == 0;
  gpu_write(gpu, 0, 0, 4);
  gpu_write(gpu, 0, (1u << 16) | 1u, 4); // 1x1 upload, data pending
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 26)) == 0 && (s & (1u << 28)) != 0;
  gpu_write(gpu, 4, 0x01000000u, 4); // GP1(01) aborts the upload
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 26)) != 0;

  gpu_write(gpu, 0, 0xC0000000u, 4); // 1x1 readback
  gpu_write(gpu, 0, 0, 4);
  gpu_write(gpu, 0, (1u << 16) | 1u, 4);
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 27)) != 0 && (s & (1u << 26)) == 0;
  gpu_write(gpu, 4, 0x04000003u, 4); // GPUREAD-to-CPU: DREQ mirrors RFFL
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 25)) != 0;
  (void)gpu_read(gpu, 0, 4);
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 27)) == 0 && (s & (1u << 26)) != 0 &&
            (s & (1u << 25)) == 0;

  gpu_write(gpu, 4, 0x04000002u, 4); // CPU-to-GP0: DREQ mirrors WFEP
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 25)) != 0;
  gpu_write(gpu, 0, 0xA0000000u, 4);
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 25)) == 0;
  gpu_write(gpu, 4, 0x01000000u, 4);

  gpu_write(gpu, 4, 0x04000001u, 4); // FIFO direction requests DMA continuously
  s = gpustat(gpu);
  stat_ok = stat_ok && (s & (1u << 25)) != 0;
  gpu_write(gpu, 4, 0x04000000u, 4); // back to off

  std::println("transfer gpustat: {}", stat_ok ? "ok" : "FAIL");
  return stat_ok;
}

// Synthetic rasterizer workload. It measures the span writers directly so a
// change can be compared without the game's CD and CPU variance.
static bool run_raster() {
  Arena* arena = arena_create(16 << 20);
  DCHECK(arena);
  DEFER({ arena_destroy(arena); });

  u16* vram = push_array(arena, u16, GPU_VRAM_PIXELS);
  mem_zero(vram, GPU_VRAM_PIXELS * (iz)sizeof(u16));

  // Four-bit page at (0,0), CLUT at (0,256). Index zero stays transparent.
  for (u32 y = 0; y < 256; y++) {
    for (u32 x = 0; x < 256; x += 4) {
      u16 word = (u16)(((x + 0) & 0xF) | (((x + 1) & 0xF) << 4) |
                       (((x + 2) & 0xF) << 8) | (((x + 3) & 0xF) << 12));
      vram[(iz)y * GPU_VRAM_WIDTH + (x >> 2)] = word;
    }
  }
  for (u32 i = 0; i < 16; i++) {
    vram[(iz)256 * GPU_VRAM_WIDTH + i] =
        (u16)(i == 0
                  ? 0
                  : (0x8000u | (i * 2u) | ((i * 4u) << 5) | ((i * 8u) << 10)));
  }

  // Eight-bit page at (256,0) and 16-bit page at (512,0).
  for (u32 y = 0; y < 256; y++) {
    for (u32 x = 0; x < 256; x += 2) {
      u16 word = (u16)(((x & 0xFF) << 0) | (((x + 1) & 0xFF) << 8));
      vram[(iz)y * GPU_VRAM_WIDTH + 256 + (x >> 1)] = word;
      vram[(iz)y * GPU_VRAM_WIDTH + 512 + x] =
          (u16)(0x8000u | ((x * 3u) & 0x7FFFu));
      vram[(iz)y * GPU_VRAM_WIDTH + 512 + x + 1] =
          (u16)(0x8000u | ((y * 5u) & 0x7FFFu));
    }
  }

  RasterState state{};
  state.area_right = 319;
  state.area_bottom = 239;

  auto make_triangle = [](u16 flags, u16 tpage, u16 clut, u8 shade,
                          u16 leg = 255) {
    RasterPrim prim{};
    prim.kind = PrimKind::Triangle;
    prim.flags = flags;
    prim.count = 3;
    prim.clut = clut;
    prim.tpage = tpage;
    prim.verts[0] = {0, 0, shade, shade, shade, 0, 0};
    prim.verts[1] = {leg, 0, shade, shade, shade, (u8)leg, 0};
    prim.verts[2] = {0, leg, shade, shade, shade, 0, (u8)leg};
    return prim;
  };

  u32 const ITERATIONS = 2000;
  u32 const TRI_PIXELS = 255u * 255u / 2u;
  // Small triangles run far more iterations so the timed region stays long
  // enough for stable rates; setup cost dominates at this size.
  u32 const SMALL_ITERATIONS = 1000000;
  u32 const SMALL_TRI_PIXELS = 16u * 16u / 2u;

  struct Case {
    char const* name;
    RasterPrim prim;
    u32 iterations;
    u32 tri_pixels;
    s32 offset_x = 0;
  };
  Case cases[] = {
      {"textured 4bpp",
       make_triangle((u16)(PRIM_TEXTURED | PRIM_GOURAUD), 0, (u16)(256 << 6),
                     128),
       ITERATIONS, TRI_PIXELS},
      {"textured 8bpp",
       make_triangle((u16)(PRIM_TEXTURED | PRIM_GOURAUD), (u16)(1u << 7),
                     (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS},
      {"textured 16bpp",
       make_triangle((u16)(PRIM_TEXTURED | PRIM_GOURAUD), (u16)(2u << 7),
                     (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS},
      {"textured 4bpp flat",
       make_triangle((u16)PRIM_TEXTURED, 0, (u16)(256 << 6), 128), ITERATIONS,
       TRI_PIXELS},
      {"textured 4bpp semi flat",
       make_triangle((u16)(PRIM_TEXTURED | PRIM_SEMI), 0, (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS},
      {"textured 4bpp raw flat",
       make_triangle((u16)(PRIM_TEXTURED | PRIM_RAW), 0, (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS},
      {"textured 8bpp semi flat",
       make_triangle((u16)(PRIM_TEXTURED | PRIM_SEMI), (u16)(1u << 7),
                     (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS},
      {"textured 8bpp flat",
       make_triangle((u16)PRIM_TEXTURED, (u16)(1u << 7), (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS},
      {"textured 16bpp flat",
       make_triangle((u16)PRIM_TEXTURED, (u16)(2u << 7), (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS},
      {"gouraud", make_triangle((u16)PRIM_GOURAUD, 0, 0, 128), ITERATIONS,
       TRI_PIXELS},
      {"untextured flat", make_triangle(0, 0, 0, 128), ITERATIONS, TRI_PIXELS},
      {"untextured flat semi", make_triangle((u16)PRIM_SEMI, 0, 0, 128),
       ITERATIONS, TRI_PIXELS},
      {"untextured gouraud semi",
       make_triangle((u16)(PRIM_GOURAUD | PRIM_SEMI), 0, 0, 128), ITERATIONS,
       TRI_PIXELS},
      {"flat small", make_triangle(0, 0, 0, 128, 16), SMALL_ITERATIONS,
       SMALL_TRI_PIXELS},
      {"textured flat small",
       make_triangle((u16)PRIM_TEXTURED, 0, (u16)(256 << 6), 128, 16),
       SMALL_ITERATIONS, SMALL_TRI_PIXELS},
      {"gouraud small", make_triangle((u16)PRIM_GOURAUD, 0, 0, 128, 16),
       SMALL_ITERATIONS, SMALL_TRI_PIXELS},
      {"textured gouraud small",
       make_triangle((u16)(PRIM_TEXTURED | PRIM_GOURAUD), 0, (u16)(256 << 6),
                     128, 16),
       SMALL_ITERATIONS / 4u, SMALL_TRI_PIXELS},
      {"4bpp clear", make_triangle((u16)(PRIM_TEXTURED | PRIM_GOURAUD), 0,
                                   (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS, 400},
      {"8bpp clear",
       make_triangle((u16)(PRIM_TEXTURED | PRIM_GOURAUD), (u16)(1u << 7),
                     (u16)(256 << 6), 128),
       ITERATIONS, TRI_PIXELS, 400},
  };

  for (Case& item : cases) {
    RasterState case_state = state;
    if (item.offset_x != 0) {
      case_state.offset_x = item.offset_x;
      case_state.area_right = 1023;
      case_state.area_bottom = 511;
    }
    u64 start = machine_profile_now_ns();
    for (u32 i = 0; i < item.iterations; i++) {
      raster_draw(vram, &case_state, &item.prim);
    }
    f64 seconds = (f64)(machine_profile_now_ns() - start) / 1'000'000'000.0;
    f64 pixels = (f64)item.iterations * (f64)item.tri_pixels;
    std::println("raster {:>14}: {:.3f} s  {:.1f} Mtris/s  {:.1f} Mpx/s",
                 item.name, seconds,
                 (f64)item.iterations / seconds / 1'000'000.0,
                 pixels / seconds / 1'000'000.0);
  }

  RasterPrim fill{};
  fill.kind = PrimKind::Rect;
  fill.count = 1;
  fill.size_x = 320;
  fill.size_y = 240;
  fill.verts[0] = {0, 0, 200, 40, 90, 0, 0};
  u64 start = machine_profile_now_ns();
  for (u32 i = 0; i < ITERATIONS; i++) {
    raster_draw(vram, &state, &fill);
  }
  f64 seconds = (f64)(machine_profile_now_ns() - start) / 1'000'000'000.0;
  f64 pixels = (f64)ITERATIONS * 320.0 * 240.0;
  std::println("raster {:>14}: {:.3f} s  {:.1f} Mrect/s  {:.1f} Mpx/s",
               "solid rect", seconds, (f64)ITERATIONS / seconds / 1'000'000.0,
               pixels / seconds / 1'000'000.0);

  u32 const SMALL_RECTS = 200000;
  struct RectCase {
    char const* name;
    RasterState state;
    RasterPrim prim;
  };
  RasterPrim textured_rect{};
  textured_rect.kind = PrimKind::Rect;
  textured_rect.flags = (u16)PRIM_TEXTURED;
  textured_rect.count = 1;
  textured_rect.clut = (u16)(256 << 6);
  textured_rect.size_x = 16;
  textured_rect.size_y = 16;
  textured_rect.verts[0] = {0, 0, 200, 40, 90, 0, 0};
  RasterState state8 = state;
  state8.tpage.value = 1u << 7;
  RectCase rect_cases[] = {
      {"4bpp rect", state, textured_rect},
      {"8bpp rect", state8, textured_rect},
  };
  for (RectCase& item : rect_cases) {
    u64 rstart = machine_profile_now_ns();
    for (u32 i = 0; i < SMALL_RECTS; i++) {
      raster_draw(vram, &item.state, &item.prim);
    }
    f64 rseconds =
        (f64)(machine_profile_now_ns() - rstart) / 1'000'000'000.0;
    f64 rpixels = (f64)SMALL_RECTS * 16.0 * 16.0;
    std::println("raster {:>14}: {:.3f} s  {:.1f} Mrect/s  {:.1f} Mpx/s",
                 item.name, rseconds,
                 (f64)SMALL_RECTS / rseconds / 1'000'000.0,
                 rpixels / rseconds / 1'000'000.0);
  }
  return true;
}

// Synthetic JIT-heavy code-generation workload. The guest loop exercises
// overflow-checked arithmetic, unaligned loads/stores, multiply/divide, COP0
// moves, and a function called from two alternating call sites. It runs once
// through the chained block interpreter and once with the host JIT attached.
static bool run_codegen_pass(u64 budget, bool use_jit, f64* out_seconds,
                             u64* out_cycles, u64* out_compiles,
                             u64* out_patches) {
  Arena* arena = arena_create(64 << 20);
  DCHECK(arena);
  DEFER({ arena_destroy(arena); });
  Machine* machine = machine_create(arena, MachineConfig{});
  DCHECK(machine);
  DEFER({ machine_destroy(machine); });
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->enabled = true;

  if (use_jit) {
#if SLOP_ENABLE_JIT
    if (!jit_host_supported()) {
      std::println(stderr, "JIT is not available on this host");
      return false;
    }
    cache->jit = jit_create(machine->persistent);
    if (cache->jit == nullptr) {
      std::println(stderr, "could not create the JIT backend");
      return false;
    }
#else
    std::println(stderr, "this build has no JIT backend");
    return false;
#endif
  }

  auto enc_i = [](u32 op, u32 rs, u32 rt, u32 imm) {
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFFu);
  };
  auto enc_r = [](u32 rs, u32 rt, u32 rd, u32 sa, u32 funct) {
    return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | funct;
  };
  auto enc_cop0 = [](u32 rs, u32 rt, u32 rd) {
    return (0x10u << 26) | (rs << 21) | (rt << 16) | (rd << 11);
  };
  auto enc_j = [](u32 op, u32 target) {
    return (op << 26) | ((target >> 2) & 0x03FFFFFFu);
  };

  u32 const base = 0x00180000u;
  u32 const data = base + 0x1000u;
  u32 const func = base + 0x200u;
  u32 pos = base;
  auto emit = [&](u32 word) {
    bus_write32(bus, pos, word);
    pos += 4;
  };
  auto branch = [&](u32 op, u32 rs, u32 rt, u32 target) {
    u32 const delta = (target - (pos + 4u)) >> 2;
    return enc_i(op, rs, rt, delta);
  };

  emit(enc_i(0x0F, 0, 8, 0x0012));  // lui t0, 0x0012
  emit(enc_i(0x0D, 8, 8, 0x3456));  // ori t0, t0, 0x3456
  emit(enc_i(0x09, 0, 9, 0x0123));  // addiu t1, zero, 0x123
  emit(enc_i(0x0F, 0, 10, data >> 16));
  emit(enc_i(0x0D, 10, 10, data & 0xFFFFu)); // data base in t2
  u32 const loop = pos;
  emit(enc_r(8, 9, 11, 0, 0x20));   // add t3, t0, t1
  emit(enc_r(11, 8, 12, 0, 0x22));  // sub t4, t3, t0
  emit(enc_i(0x08, 12, 12, 7));     // addi t4, t4, 7
  emit(enc_i(0x2A, 10, 12, 1));     // swl t4, 1(t2)
  emit(enc_i(0x2E, 10, 12, 5));     // swr t4, 5(t2)
  emit(enc_i(0x22, 10, 13, 1));     // lwl t5, 1(t2)
  emit(enc_i(0x26, 10, 14, 5));     // lwr t6, 5(t2)
  emit(enc_r(8, 9, 0, 0, 0x18));    // mult t0, t1
  emit(enc_r(0, 0, 15, 0, 0x12));   // mflo t7
  emit(enc_r(13, 9, 0, 0, 0x1B));   // divu t5, t1
  emit(enc_r(0, 0, 16, 0, 0x10));   // mfhi s0
  emit(enc_cop0(4, 12, 8));         // mtc0 t4, BADVADDR
  emit(enc_cop0(0, 17, 8));         // mfc0 s1, BADVADDR
  emit(enc_cop0(0, 18, 15));        // mfc0 s2, PRID
  emit(enc_j(0x03, func));          // jal func (call site 1)
  emit(0);                          // delay slot
  emit(enc_j(0x03, func));          // jal func (call site 2)
  emit(0);                          // delay slot
  emit(branch(0x04, 0, 0, loop));   // beq zero, zero, loop
  emit(enc_i(0x09, 11, 11, 1));     // delay slot: addiu t3, t3, 1

  bus_write32(bus, func + 0, enc_i(0x09, 19, 19, 1)); // addiu s3, s3, 1
  bus_write32(bus, func + 4, enc_r(31, 0, 0, 0, 0x08)); // jr ra
  bus_write32(bus, func + 8, 0);                        // delay slot

  Cpu* cpu = &machine->cpu;
  cpu->pc = base;
  cpu->next_pc = base + 4;
  cpu->current_pc = base;
  cpu->cycles_total = 0;

  u64 const start_ns = machine_profile_now_ns();
  cpu_run_until(cpu, bus, cache, budget, {});
  u64 const end_ns = machine_profile_now_ns();

  *out_cycles = cpu->cycles_total;
  *out_seconds = (f64)(end_ns - start_ns) / 1'000'000'000.0;
  *out_compiles = 0;
  *out_patches = 0;
#if SLOP_ENABLE_JIT
  if (cache->jit != nullptr) {
    *out_compiles = jit_compile_count(cache->jit);
    *out_patches = jit_patch_count(cache->jit);
  }
#endif

  bool const ok = cpu->gpr[18] == CPU_PRID_VALUE && cpu->gpr[17] == cpu->gpr[12] &&
                  cpu->gpr[19] > 0 && cpu->cycles_total >= budget;
  if (!ok) {
    std::println(stderr,
                 "jit-codegen check failed: s1={:08x} s2={:08x} t4={:08x} "
                 "s3={} cycles={}",
                 cpu->gpr[17], cpu->gpr[18], cpu->gpr[12], cpu->gpr[19],
                 cpu->cycles_total);
  }
  return ok;
}

static bool run_low_ram_codegen_pass(u64 budget, bool use_jit,
                                     f64* out_seconds, u64* out_cycles,
                                     u64* out_compiles, u64* out_patches);

static bool run_jit_codegen(u64 budget) {
  f64 block_seconds = 0.0;
  f64 jit_seconds = 0.0;
  u64 block_cycles = 0;
  u64 jit_cycles = 0;
  u64 block_compiles = 0;
  u64 block_patches = 0;
  u64 jit_compiles = 0;
  u64 jit_patches = 0;
  if (!run_codegen_pass(budget, false, &block_seconds, &block_cycles,
                        &block_compiles, &block_patches) ||
      !run_codegen_pass(budget, true, &jit_seconds, &jit_cycles,
                        &jit_compiles, &jit_patches)) {
    return false;
  }
  auto rate = [](u64 cycles, f64 seconds) {
    return seconds > 0.0 ? (f64)cycles / seconds : 0.0;
  };
  std::println("jit-codegen: block {:.3f} s  {:.0f} cycles/s  ({} cycles)",
               block_seconds, rate(block_cycles, block_seconds), block_cycles);
  std::println("jit-codegen: jit   {:.3f} s  {:.0f} cycles/s  ({} cycles, {} "
               "compiles, {} patches)",
               jit_seconds, rate(jit_cycles, jit_seconds), jit_cycles,
               jit_compiles, jit_patches);
  f64 low_block_seconds = 0.0;
  f64 low_jit_seconds = 0.0;
  u64 low_block_cycles = 0;
  u64 low_jit_cycles = 0;
  u64 low_block_compiles = 0;
  u64 low_block_patches = 0;
  u64 low_jit_compiles = 0;
  u64 low_jit_patches = 0;
  if (!run_low_ram_codegen_pass(budget, false, &low_block_seconds,
                                &low_block_cycles, &low_block_compiles,
                                &low_block_patches) ||
      !run_low_ram_codegen_pass(budget, true, &low_jit_seconds,
                                &low_jit_cycles, &low_jit_compiles,
                                &low_jit_patches)) {
    return false;
  }
  std::println("jit-codegen: lowram block {:.3f} s  {:.0f} cycles/s  ({} "
               "cycles)",
               low_block_seconds, rate(low_block_cycles, low_block_seconds),
               low_block_cycles);
  std::println("jit-codegen: lowram jit   {:.3f} s  {:.0f} cycles/s  ({} "
               "cycles, {} compiles, {} patches)",
               low_jit_seconds, rate(low_jit_cycles, low_jit_seconds),
               low_jit_cycles, low_jit_compiles, low_jit_patches);
  return true;
}

static bool run_low_ram_codegen_pass(u64 budget, bool use_jit,
                                     f64* out_seconds, u64* out_cycles,
                                     u64* out_compiles, u64* out_patches) {
  Arena* arena = arena_create(64 << 20);
  DCHECK(arena);
  DEFER({ arena_destroy(arena); });
  Machine* machine = machine_create(arena, MachineConfig{});
  DCHECK(machine);
  DEFER({ machine_destroy(machine); });
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->enabled = true;
  if (use_jit) {
#if SLOP_ENABLE_JIT
    if (!jit_host_supported()) {
      std::println(stderr, "JIT is not available on this host");
      return false;
    }
    cache->jit = jit_create(machine->persistent);
    if (cache->jit == nullptr) {
      std::println(stderr, "could not create the JIT backend");
      return false;
    }
#else
    std::println(stderr, "this build has no JIT backend");
    return false;
#endif
  }

  u32 const main_pc = 0x00180000u;
  u32 const helper_pc = 0x00002000u;
  bus_write32(bus, main_pc + 0, 0x25080001u); // addiu t0, t0, 1
  bus_write32(bus, main_pc + 4,
              0x0C000000u | ((helper_pc >> 2) & 0x03FFFFFFu)); // jal helper
  bus_write32(bus, main_pc + 8, 0);
  bus_write32(bus, main_pc + 12,
              0x08000000u | ((main_pc >> 2) & 0x03FFFFFFu)); // j main
  bus_write32(bus, main_pc + 16, 0);
  bus_write32(bus, helper_pc + 0, 0x25290001u); // addiu t1, t1, 1
  bus_write32(bus, helper_pc + 4, 0x03E00008u); // jr ra
  bus_write32(bus, helper_pc + 8, 0);

  Cpu* cpu = &machine->cpu;
  auto reset_program = [&]() {
    cpu_reset(cpu);
    cpu->pc = main_pc;
    cpu->next_pc = main_pc + 4;
    cpu->current_pc = main_pc;
    bus->fault = false;
    bus->immediate = false;
  };

  reset_program();
  u64 const start_ns = machine_profile_now_ns();
  cpu_run_until(cpu, bus, cache, budget, {});
  u64 const end_ns = machine_profile_now_ns();
  *out_cycles = cpu->cycles_total;
  *out_seconds = (f64)(end_ns - start_ns) / 1'000'000'000.0;
  *out_compiles = 0;
  *out_patches = 0;
#if SLOP_ENABLE_JIT
  if (cache->jit != nullptr) {
    *out_compiles = jit_compile_count(cache->jit);
    *out_patches = jit_patch_count(cache->jit);
  }
#endif

  bool stable_ok = true;
  if (use_jit) {
    CachedBlock* helper =
        code_cache_lookup(cache, bus, helper_pc, nullptr, 0);
    stable_ok = bus->low_ram_protected && !bus->low_ram_dirty &&
                helper != nullptr && helper->jit_chain_entry != nullptr;
  }

  // Patch the low-RAM helper to overwrite t1 with a large constant. If stale
  // code survived the write, the second run would increment t1 instead.
  bus_write32(bus, helper_pc, 0x3C091234u); // lui t1, 0x1234
  reset_program();
  cpu_run_until(cpu, bus, cache, 4000, {});
  bool const patched_ok = cpu->gpr[8] != 0 && cpu->gpr[9] == 0x12340000u;
  if (!stable_ok || !patched_ok) {
    std::println(stderr,
                 "low-RAM codegen check failed: stable={} patched={} "
                 "protected={} dirty={} t0={} t1={:08x}",
                 stable_ok, patched_ok, bus->low_ram_protected,
                 bus->low_ram_dirty, cpu->gpr[8], cpu->gpr[9]);
  }
  return stable_ok && patched_ok;
}

// Direct GP0 command writes from JIT-compiled guest code. The loop writes
// three GP0 words per fill command; after the first call site faults, the
// patched slow stubs complete each device write and resume the block without a
// scheduler round trip.
static bool run_jit_gpu(u64 budget) {
#if SLOP_ENABLE_JIT
  if (!jit_host_supported()) {
    std::println(stderr, "JIT is not available on this host");
    return false;
  }
  Arena* arena = arena_create(64 << 20);
  DCHECK(arena);
  DEFER({ arena_destroy(arena); });
  Machine* machine = machine_create(arena, MachineConfig{});
  if (machine->bus.fastmem_base == nullptr) {
    std::println(stderr, "jit-gpu requires the guest fastmem window");
    return false;
  }
  machine->cache.jit = jit_create(machine->persistent);
  if (machine->cache.jit == nullptr) {
    std::println(stderr, "could not create the JIT backend");
    return false;
  }
  machine_set_spu_clock(machine, SpuClock::Host);

  u32 const base = 0x00100000u;
  auto write = [&](u32 offset, u32 word) {
    bus_write32(&machine->bus, base + offset, word);
  };
  write(0, 0x3C081F80);  // lui t0, 0x1F80
  write(4, 0x35081810);  // ori t0, t0, 0x1810 (GP0)
  write(8, 0x3C090200);  // lui t1, 0x0200
  write(12, 0x352900FF); // ori t1, t1, 0x00FF (fill command/color)
  write(16, 0xAD090000); // sw t1, 0(t0)
  write(20, 0xAD000000); // sw zero, 0(t0)  (xy = 0,0)
  write(24, 0x3C0A0001); // lui t2, 0x0001
  write(28, 0x354A0010); // ori t2, t2, 0x0010 (wh = 1x16)
  write(32, 0xAD0A0000); // sw t2, 0(t0)
  write(36, 0x08000000u | ((base >> 2) & 0x03FFFFFFu)); // j base
  write(40, 0);          // delay slot

  machine->cpu.pc = base;
  machine->cpu.next_pc = base + 4;
  machine->cpu.current_pc = base;
  u64 const start = machine_profile_now_ns();
  u64 const cycles = machine_run(machine, budget, false);
  u64 const end = machine_profile_now_ns();
  f64 const seconds = (f64)(end - start) / 1'000'000'000.0;
  u64 const words = machine->gpu.gpu_stats.command_words +
                    machine->gpu.gpu_stats.data_words;
  bool const vram_ok = (machine->gpu.vram[0] & 0x7FFFu) == 0x001Fu;
  std::println("jit-gpu:   {:.3f} s  {} fills  {} fill_px  {} words  {:.1f} "
               "Mwords/s  {:.0f} cycles/s  vram {:04x} {}",
               seconds, machine->gpu.gpu_stats.primitives,
               machine->gpu.gpu_stats.fill_pixels, words,
               seconds > 0.0 ? (f64)words / seconds / 1'000'000.0 : 0.0,
               seconds > 0.0 ? (f64)cycles / seconds : 0.0,
               machine->gpu.vram[0], vram_ok ? "ok" : "FAIL");
  return vram_ok && machine->gpu.gpu_stats.fill_pixels > 0 &&
         jit_patch_count(machine->cache.jit) > 0;
#else
  (void)budget;
  std::println(stderr, "this build has no JIT backend");
  return false;
#endif
}

struct SpuBenchSink {
  u64 hash = 1469598103934665603ull;
  u32 frames = 0;
};

static void spu_bench_push(void* ctx, s16 const* frames, u32 frame_count) {
  SpuBenchSink* sink = (SpuBenchSink*)ctx;
  for (u32 i = 0; i < frame_count * 2u; i++) {
    sink->hash = (sink->hash ^ (u16)frames[i]) * 1099511628211ull;
  }
  sink->frames += frame_count;
}

struct SpuBenchCd {
  u32 index;
};

static void spu_bench_cd_frame(void* ctx, s16* left, s16* right) {
  SpuBenchCd* cd = (SpuBenchCd*)ctx;
  u32 n = cd->index++;
  *left = (s16)((n * 1103515245u + 12345u) >> 16);
  *right = (s16)((n * 1664525u + 1013904223u) >> 16);
}

static void spu_bench_cd_block(void* ctx, s16* interleaved, u32 frames) {
  SpuBenchCd* cd = (SpuBenchCd*)ctx;
  for (u32 i = 0; i < frames; i++) {
    u32 n = cd->index++;
    interleaved[i * 2] = (s16)((n * 1103515245u + 12345u) >> 16);
    interleaved[i * 2 + 1] = (s16)((n * 1664525u + 1013904223u) >> 16);
  }
}

static bool run_spu() {
  Arena* arena = arena_create(8 << 20);
  DCHECK(arena);
  DEFER({ arena_destroy(arena); });

  u32 const CHUNK_FRAMES = 735;
  u32 const CHUNKS = 2000; // ~33 s of 44.1 kHz audio
  u32 const VOICES = 16;
  struct Case {
    char const* name;
    bool mixed;
    bool cd;
  };
  Case const cases[] = {
      {"plain", false, false},
      {"mixed", true, false},
      {"cd", false, true},
  };

  for (Case const& item : cases) {
    Spu* spu = push_struct(arena, Spu);
    u8* ram = push_array(arena, u8, SPU_RAM_SIZE);
    SpuBenchSink bench_sink{};
    SpuAudioSink sink{
        .push = spu_bench_push,
        .ctx = &bench_sink,
    };
    spu_init(spu, ram, &sink);

    // 16 blocks per voice, looping at block 15. Block headers cover every
    // ADPCM filter and the shift range; payloads are deterministic noise.
    u32 rng = 0x12345678u;
    for (u32 v = 0; v < VOICES; v++) {
      u8* base = ram + (iz)v * 1024;
      for (u32 block = 0; block < 16; block++) {
        u8* b = base + block * 16;
        u32 shift = (block + v) % 13u;
        u32 filter = (block * 3u + v) % 5u;
        b[0] = (u8)(shift | (filter << 4));
        b[1] = block == 0
                   ? (u8)SPU_ADPCM_LOOP_START
                   : (block == 15
                          ? (u8)(SPU_ADPCM_LOOP_END | SPU_ADPCM_LOOP_REPEAT)
                          : 0u);
        for (u32 i = 2; i < 16; i++) {
          rng = rng * 1664525u + 1013904223u;
          b[i] = (u8)(rng >> 24);
        }
      }
    }

    for (u32 v = 0; v < VOICES; v++) {
      u32 const base = v * SPU_VOICE_REG_SIZE;
      u16 left = (u16)(0x1800u + (v & 3u) * 0x200u);
      u16 right = (u16)(left - ((v & 1u) != 0 ? 0x400u : 0u));
      spu_write(spu, base + SPU_VOICE_VOLL * 2u, left, 2);
      spu_write(spu, base + SPU_VOICE_VOLR * 2u, right, 2);
      spu_write(spu, base + SPU_VOICE_PITCH * 2u,
                (u16)(0x0E00u + (v & 3u) * 0x100u), 2);
      spu_write(spu, base + SPU_VOICE_SSA * 2u, (u16)(v * 128u), 2);
      u16 adsr1 = (u16)(0x0Au | (3u << 4) | ((v & 3u) << 8) | (10u << 10));
      u16 adsr2 = (u16)(0x10u | (0u << 6) | (0x10u << 8));
      spu_write(spu, base + SPU_VOICE_ADSR1 * 2u, adsr1, 2);
      spu_write(spu, base + SPU_VOICE_ADSR2 * 2u, adsr2, 2);
    }

    if (item.mixed) {
      spu_write(spu, SPU_OFFSET_PMON0, 0x2222u, 2);
      spu_write(spu, SPU_OFFSET_PMON1, 0u, 2);
      spu_write(spu, SPU_OFFSET_NON0, 0x0080u, 2);
      spu_write(spu, SPU_OFFSET_NON1, 0u, 2);
      for (u32 v = 0; v < VOICES; v += 3) {
        u32 const base = v * SPU_VOICE_REG_SIZE;
        spu_write(spu, base + SPU_VOICE_VOLL * 2u,
                  (u16)(0x8000u | (12u << 2)), 2);
        spu_write(spu, base + SPU_VOICE_VOLR * 2u,
                  (u16)(0x8000u | (13u << 2)), 2);
      }
    }

    if (item.cd) {
      static SpuBenchCd cd{};
      cd.index = 0;
      spu->cd_source.frame = spu_bench_cd_frame;
      spu->cd_source.frame_block = spu_bench_cd_block;
      spu->cd_source.ctx = &cd;
    }

    spu_write(spu, SPU_OFFSET_MVOLL, 0x3FFFu, 2);
    spu_write(spu, SPU_OFFSET_MVOLR, 0x3FFFu, 2);
    if (item.cd) {
      spu_write(spu, SPU_OFFSET_AVOLL, 0x7FFFu, 2);
      spu_write(spu, SPU_OFFSET_AVOLR, 0x7FFFu, 2);
    }
    spu_write(spu, SPU_OFFSET_SPUCNT, item.cd ? 0xC001u : 0xC000u, 2);
    spu_write(spu, SPU_OFFSET_KON0, 0xFFFFu, 2);

    u64 const start = machine_profile_now_ns();
    for (u32 chunk = 0; chunk < CHUNKS; chunk++) {
      spu_advance_frames(spu, CHUNK_FRAMES);
    }
    f64 const seconds = (f64)(machine_profile_now_ns() - start) / 1e9;
    f64 const frames = (f64)CHUNKS * (f64)CHUNK_FRAMES;
    std::println("spu {:>10}: {:.3f} s  {:.1f} Mframes/s  {:.1f} Mcycles/s  "
                 "hash {:016x}",
                 item.name, seconds, frames / seconds / 1e6,
                 frames * (f64)SPU_SAMPLE_CYCLES / seconds / 1e6,
                 bench_sink.hash);
    CHECK(bench_sink.frames == (u32)frames);
  }
  return true;
}

static f64 rate(RunResult const& result) {
  return result.seconds > 0.0 ? (f64)result.cycles / result.seconds : 0.0;
}

int main(int argc, char** argv) {
  // The report below stays plain println (scripts parse it); the log only
  // carries core diagnostics such as the CD-ROM trace.
  slop::log::init(slop::log::Level::Info);
  DEFER({ slop::log::shutdown(); });

  Options options;
  if (!parse_options(argc, argv, &options)) {
    return 1;
  }

  if (options.path == BenchPath::Raster) {
    return run_raster() ? 0 : 1;
  }

  if (options.path == BenchPath::Transfers) {
    return run_transfers() ? 0 : 1;
  }

  if (options.path == BenchPath::Gte) {
    return run_gte() ? 0 : 1;
  }

  if (options.path == BenchPath::Spu) {
    return run_spu() ? 0 : 1;
  }

  if (options.path == BenchPath::JitGpu) {
    return run_jit_gpu(options.cycles) ? 0 : 1;
  }

  if (options.path == BenchPath::JitCodegen) {
    return run_jit_codegen(options.cycles) ? 0 : 1;
  }

  if (options.path == BenchPath::Game) {
    if (options.frames == 0) {
      options.frames = 300;
    }
    RunResult game{};
    if (!run_game(options, &game)) {
      return 1;
    }
    f64 fps = game.seconds > 0.0 ? (f64)game.fields / game.seconds : 0.0;
    f64 ms = game.fields > 0 ? game.seconds * 1000.0 / (f64)game.fields : 0.0;
    f64 cycles_per_s = rate(game);
    std::println(
        "game:      {:.3f} s  {} fields  {:.2f} ms/field  {:.1f} fields/s",
        game.seconds, game.fields, ms, fps);
    std::println("cycles:    {}  {:.0f} cycles/s  ({} compiles, {} patches)",
                 game.cycles, cycles_per_s, game.compiles, game.patches);
    if (options.profile) {
      print_profile(game.profile, game.seconds, game.fields);
    }
    if (options.stats) {
      print_run_stats(game.stats, game.gpu_stats);
    }
    return 0;
  }

  bool run_precise_path = options.path == BenchPath::Precise ||
                          options.path == BenchPath::Both ||
                          options.path == BenchPath::All;
  bool run_scheduled_path = options.path == BenchPath::Scheduled ||
                            options.path == BenchPath::Both ||
                            options.path == BenchPath::All;
  bool run_nocache_path = options.path == BenchPath::ScheduledNoCache;
  bool run_jit_path =
      options.path == BenchPath::Jit || options.path == BenchPath::All;

  if (run_jit_path && options.jit == JitMode::Off) {
    std::println(stderr, "--path jit requires --jit on or auto");
    return 1;
  }

  bool fastmem = options.fastmem != FastmemMode::Off;

  RunResult precise{};
  if (run_precise_path) {
    if (!run_precise(options.rom, options.cycles, options.profile,
                     options.stats, fastmem, &precise)) {
      return 1;
    }
  }

  RunResult scheduled{};
  if (run_scheduled_path) {
    if (!run_scheduled(options.rom, options.cycles, true, false, options.jit,
                       fastmem, options.stats, options.validate_scheduler,
                       &scheduled)) {
      return 1;
    }
  }

  RunResult jit{};
  if (run_jit_path) {
    if (!run_scheduled(options.rom, options.cycles, true, true, options.jit,
                       fastmem, options.stats, options.validate_scheduler,
                       &jit)) {
      return 1;
    }
  }

  RunResult nocache{};
  if (run_nocache_path) {
    if (!run_scheduled(options.rom, options.cycles, false, false, options.jit,
                       fastmem, options.stats, options.validate_scheduler,
                       &nocache)) {
      return 1;
    }
  }

  std::println("benchmark: {}", options.rom);
  std::println("cycles:    {}", options.cycles);

  if (run_precise_path) {
    std::println("precise:   {:.3f} s  {:.0f} cycles/s", precise.seconds,
                 rate(precise));
    if (options.profile) {
      print_profile(precise.profile, precise.seconds);
    }
    if (options.stats) {
      print_run_stats(precise.stats, precise.gpu_stats);
    }
  }
  if (run_nocache_path) {
    std::println("nocache:   {:.3f} s  {:.0f} cycles/s", nocache.seconds,
                 rate(nocache));
    if (options.stats) {
      print_run_stats(nocache.stats, nocache.gpu_stats);
    }
  }
  if (run_scheduled_path) {
    std::println("scheduled: {:.3f} s  {:.0f} cycles/s", scheduled.seconds,
                 rate(scheduled));
    if (options.stats) {
      print_run_stats(scheduled.stats, scheduled.gpu_stats);
    }
  }
  if (run_jit_path) {
    std::println(
        "jit:       {:.3f} s  {:.0f} cycles/s  ({} compiles, {} patches)",
        jit.seconds, rate(jit), jit.compiles, jit.patches);
    if (options.stats) {
      print_run_stats(jit.stats, jit.gpu_stats);
    }
  }
  if (options.path == BenchPath::Both) {
    f64 ratio = rate(precise) > 0.0 ? rate(scheduled) / rate(precise) : 0.0;
    std::println("ratio:     {:.2f}x", ratio);
  }
  if (options.path == BenchPath::All) {
    f64 scheduled_vs_precise =
        rate(precise) > 0.0 ? rate(scheduled) / rate(precise) : 0.0;
    f64 jit_vs_precise = rate(precise) > 0.0 ? rate(jit) / rate(precise) : 0.0;
    f64 jit_vs_scheduled =
        rate(scheduled) > 0.0 ? rate(jit) / rate(scheduled) : 0.0;
    std::println("scheduled/precise: {:.2f}x", scheduled_vs_precise);
    std::println("jit/precise:       {:.2f}x", jit_vs_precise);
    std::println("jit/scheduled:     {:.2f}x", jit_vs_scheduled);
  }
  return 0;
}
