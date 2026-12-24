#include "gpu.h"
#include "jit_mode.h"
#include "machine.h"
#include "runner.h"
#include "sideload.h"
#include "str_format.h"
#include "test_harness.h"

#include <print>
#include <string_view>

inline constexpr iz PETER_MANIFEST_ENTRIES = 64;

struct PeterEntry {
  Str name;
  Str path;
};

struct PeterManifest {
  PeterEntry entries[PETER_MANIFEST_ENTRIES];
  iz count;
};

static bool parse_manifest(Str data, PeterManifest* manifest) {
  manifest->count = 0;
  Str rest = data;
  while (true) {
    Str fields[8];
    iz count = runner_manifest_fields(&rest, fields, (iz)countof(fields));
    if (count == 0) {
      break;
    }
    if (count != 2) {
      return false;
    }

    PeterEntry entry{
        .name = fields[0],
        .path = fields[1],
    };
    if (!entry.name.len || !entry.path.len) {
      return false;
    }
    if (manifest->count >= PETER_MANIFEST_ENTRIES) {
      return false;
    }
    manifest->entries[manifest->count++] = entry;
  }
  return true;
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

  GpuResult result = gpu_scan_peterlemon(&machine->gpu);
  if (result == GpuResult::Pass) {
    std::println("[{}] PASS", entry.name);
    return true;
  }
  if (result == GpuResult::Fail) {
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

  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (arg == "--manifest") {
      if (i + 1 >= argc) {
        std::println(stderr, "--manifest requires a path");
        return 1;
      }
      options.manifest = argv[++i];
    } else if (arg == "--budget") {
      if (i + 1 >= argc) {
        std::println(stderr,
                     "invalid --budget value, expected a non-negative integer");
        return 1;
      }
      if (!runner_parse_budget(str_from_cstr(argv[++i]), &options.budget)) {
        return 1;
      }
    } else if (arg == "--jit") {
      if (i + 1 >= argc) {
        std::println(stderr, "--jit requires a mode (off, on, or auto)");
        return 1;
      }
      if (!runner_parse_jit_mode(str_from_cstr(argv[++i]), &jit)) {
        return 1;
      }
    } else if (arg == "--help" || arg == "-h") {
      std::println("Usage: {} [--manifest <path>] [--budget <cycles>] [--jit "
                   "off|on|auto] "
                   "[test...]",
                   argv[0]);
      return 0;
    } else if (arg.starts_with("--")) {
      std::println(stderr, "unknown option: {}", arg);
      return 1;
    } else if (!runner_name_add(&options.names, str_from_cstr(argv[i]))) {
      std::println(stderr, "too many test names");
      return 1;
    }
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
  if (manifest.count == 0) {
    std::println(stderr, "no tests in manifest: {}", options.manifest);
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
