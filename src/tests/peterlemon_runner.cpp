#include "color.h"
#include "gpu.h"
#include "jit_mode.h"
#include "machine.h"
#include "runner.h"
#include "sideload.h"
#include "str_format.h"
#include "test_harness.h"

#include <print>

inline constexpr iz PETER_MANIFEST_ENTRIES = 64;

struct PeterEntry {
  Str name;
  Str path;
};

struct PeterManifest {
  PeterEntry entries[PETER_MANIFEST_ENTRIES];
  iz count;
};

static void usage(char const* program) {
  std::println("Usage: {} [--manifest <path>] [--budget <cycles>] [--jit "
               "off|on|auto] [test...]",
               program);
}

static bool parse_manifest(Str data, PeterManifest* manifest) {
  return runner_manifest_load(
      data, manifest->entries, &manifest->count,
      [](Str const* fields, iz count, PeterEntry* entry) {
        if (count != 2) {
          return false;
        }
        *entry = {
            .name = fields[0],
            .path = fields[1],
        };
        return entry->name.len && entry->path.len;
      });
}

enum class PeterResult : u8 {
  Unknown,
  Pass,
  Fail,
};

static PeterResult scan_peterlemon(Gpu const* gpu) {
  // PeterLemon's CPUTest template draws PASS/FAIL at x=280, below the header.
  constexpr u32 RESULT_X = 280;
  constexpr u32 RESULT_WIDTH = 40;
  constexpr u32 RESULT_TOP = 16;
  bool saw_green = false;

  for (u32 y = RESULT_TOP; y < GPU_VRAM_HEIGHT; y++) {
    for (u32 x = RESULT_X; x < RESULT_X + RESULT_WIDTH; x++) {
      u16 pixel = gpu->vram[(iz)y * GPU_VRAM_WIDTH + x];
      u32 red = color15_red(pixel);
      u32 green = color15_green(pixel);
      if (red != 0 && green == 0) {
        return PeterResult::Fail;
      }
      if (green != 0 && red == 0) {
        saw_green = true;
      }
    }
  }

  if (saw_green) {
    return PeterResult::Pass;
  }
  return PeterResult::Unknown;
}

static bool run_entry(Str base, PeterEntry const& entry, Machine* machine,
                      u32 budget) {
  machine_reset(machine);

  Str exe_path = str_join(machine->persistent, base, entry.path);
  Str data;
  if (!file_read(machine->persistent, exe_path, &data)) {
    std::println("[{}] FAIL (read)", entry.name);
    return false;
  }

  SlopExe exe;
  if (!slop_exe_load(machine, data, &exe)) {
    std::println("[{}] FAIL (load)", entry.name);
    return false;
  }

  runner_run_machine_budget(machine, budget);

  PeterResult result = scan_peterlemon(&machine->gpu);
  if (result == PeterResult::Pass) {
    std::println("[{}] PASS", entry.name);
    return true;
  }
  if (result == PeterResult::Fail) {
    std::println("[{}] FAIL", entry.name);
    return false;
  }
  std::println("[{}] UNKNOWN (no PASS/FAIL pixels)", entry.name);
  return false;
}

int main(int argc, char** argv) {
  CommonOptions options{
      .manifest = "roms/tests/peterlemon_cpu_tests.txt",
      .budget = 2'000'000,
  };
  JitMode jit = JitMode::Off;
  RunnerArgParser parser{
      .options = &options,
      .jit = &jit,
      .usage = usage,
  };
  RunnerArgResult parsed = runner_parse_args(argc, argv, &parser);
  if (parsed == RunnerArgResult::Help) {
    return 0;
  }
  if (parsed == RunnerArgResult::Error) {
    return 1;
  }

  Arena* persistent = arena_create(64 << 20);
  DEFER({ arena_destroy(persistent); });

  Str manifest_data;
  if (!file_read(persistent, str_from_cstr(options.manifest), &manifest_data)) {
    std::println(stderr, "could not read manifest: {}", options.manifest);
    return 1;
  }

  PeterManifest manifest{};
  if (!parse_manifest(manifest_data, &manifest)) {
    std::println(stderr, "invalid manifest: {}", options.manifest);
    return 1;
  }
  Str base = path_dir(str_from_cstr(options.manifest));
  Machine* machine = machine_create(persistent, MachineConfig{});

  if (!runner_enable_jit(machine, jit)) {
    return 1;
  }

  iz ran = 0;
  iz passed = 0;
  iz failed = 0;

  for (iz i = 0; i < manifest.count; i++) {
    PeterEntry const& entry = manifest.entries[i];
    if (!runner_name_selected(entry.name, &options.names)) {
      continue;
    }

    ran++;
    if (run_entry(base, entry, machine, options.budget)) {
      passed++;
    } else {
      failed++;
    }
  }

  runner_print_summary(ran, passed, failed);

  if (ran == 0) {
    return 1;
  }
  return failed == 0 ? 0 : 1;
}
