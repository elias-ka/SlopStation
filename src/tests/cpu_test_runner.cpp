#include "sideload.h"
#include "test_harness.h"

#include "jit_mode.h"
#include "machine.h"
#include "runner.h"
#include "str_format.h"

#include <print>
#include <string_view>

static void usage(char const* program) {
  std::println(
      "Usage: {} --bios <path> [--manifest <path>] [--budget <cycles>] "
      "[--jit off|on|auto] [test...]",
      program);
}

static bool run_entry(TestHarness* harness, TestEntry const* entry,
                      Str manifest_base) {
  Machine* machine = harness->machine;

  std::print("[{}] ", entry->name);

  TestEntry resolved = *entry;
  resolved.exe_path = str_join(harness->arena, manifest_base, entry->exe_path);
  resolved.log_path = str_join(harness->arena, manifest_base, entry->log_path);

  if (!file_exists(resolved.exe_path)) {
    std::println("MISSING exe: {}", resolved.exe_path);
    return false;
  }
  if (!file_exists(resolved.log_path)) {
    std::println("MISSING log: {}", resolved.log_path);
    return false;
  }

  TestResult result = harness_run_test(harness, &resolved);
  if (result.passed) {
    std::println("PASS");
    return true;
  }

  if (result.boot_error) {
    std::println("FAIL (BIOS did not reach hook)");
  } else if (result.load_error) {
    std::println("FAIL (load error)");
  } else if (result.timeout) {
    std::println("FAIL (timeout)");
  } else if (result.output_mismatch) {
    std::println("FAIL (TTY output mismatch)");
  } else {
    std::println("FAIL");
  }
  std::println(stderr, "  pc={:08x} cause={:08x} epc={:08x} tty_len={}",
               machine->cpu.pc, machine->cpu.cop0[COP0_CAUSE],
               machine->cpu.cop0[COP0_EPC], harness->tty.len);
  if (harness->tty.len > 0) {
    std::println(stderr, "  tty: {}", tty_str(&harness->tty));
  }
  return false;
}

int main(int argc, char** argv) {
  CommonOptions options{
      .manifest = "roms/tests/cpu_tests.txt",
      .budget = SIDELOAD_BOOT_BUDGET,
  };
  JitMode jit = JitMode::Off;

  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (arg == "--bios") {
      if (i + 1 >= argc) {
        std::println(stderr, "--bios requires a path");
        return 1;
      }
      options.bios = argv[++i];
    } else if (arg == "--manifest") {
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
      usage(argv[0]);
      return 0;
    } else if (arg.starts_with("--")) {
      std::println(stderr, "unknown option: {}", arg);
      usage(argv[0]);
      return 1;
    } else if (!runner_name_add(&options.names, str_from_cstr(argv[i]))) {
      std::println(stderr, "too many test names");
      return 1;
    }
  }

  if (!options.bios) {
    std::println(stderr, "missing --bios");
    usage(argv[0]);
    return 1;
  }

  Arena* persistent = arena_create(64 << 20);
  DEFER({ arena_destroy(persistent); });

  Str bios_data;
  if (!file_read(persistent, str_from_cstr(options.bios), &bios_data)) {
    std::println(stderr, "could not read BIOS: {}", options.bios);
    return 1;
  }
  if (bios_data.len != (iz)BUS_BIOS_SIZE) {
    std::println(stderr, "invalid BIOS size: expected {}, got {}",
                 (iz)BUS_BIOS_SIZE, bios_data.len);
    return 1;
  }

  MachineConfig config{
      .bios = (u8 const*)bios_data.data,
      .bios_len = bios_data.len,
  };
  Machine* machine = machine_create(persistent, config);

  if (!runner_enable_jit(machine, jit)) {
    return 1;
  }

  Str manifest_data;
  if (!file_read(persistent, str_from_cstr(options.manifest), &manifest_data)) {
    std::println(stderr, "could not read manifest: {}", options.manifest);
    return 1;
  }

  TestManifest manifest{};
  if (!manifest_load(&manifest, manifest_data)) {
    std::println(stderr, "invalid manifest: {}", options.manifest);
    return 1;
  }

  Str manifest_base = path_dir(str_from_cstr(options.manifest));

  TestHarness harness{
      .arena = persistent,
      .machine = machine,
      .cycle_budget = options.budget,
  };

  iz ran = 0;
  iz passed = 0;
  iz failed = 0;

  for (iz i = 0; i < manifest.count; i++) {
    TestEntry* entry = &manifest.entries[i];

    if (!runner_name_selected(entry->name, &options.names)) {
      continue;
    }

    ran++;
    if (run_entry(&harness, entry, manifest_base)) {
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
