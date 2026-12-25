#include "runner.h"

#include "machine.h"
#include "parse.h"

#include <print>

bool runner_name_add(NameList* list, Str name) {
  if (!list || list->count >= RUNNER_MAX_NAMES) {
    return false;
  }
  list->names[list->count++] = name;
  return true;
}

bool runner_name_selected(Str name, NameList const* list) {
  if (!list || list->count == 0) {
    return true;
  }
  for (iz i = 0; i < list->count; i++) {
    if (list->names[i] == name) {
      return true;
    }
  }
  return false;
}

iz split_fields(Str line, Str* fields, iz capacity) {
  if (!fields || capacity <= 0) {
    return 0;
  }
  iz count = 0;
  Str rest = line;
  while (count < capacity) {
    Cut cut = str_cut(rest, '|');
    fields[count++] = str_trim(cut.head);
    if (!cut.ok) {
      break;
    }
    rest = cut.tail;
  }
  return count;
}

iz runner_manifest_fields(Str* rest, Str* fields, iz capacity) {
  while (rest->len > 0) {
    Cut line = str_cut(*rest, '\n');
    *rest = line.tail;
    Str text = str_trim(line.head);
    if (text.len == 0 || text.data[0] == '#') {
      continue;
    }
    return split_fields(text, fields, capacity);
  }
  return 0;
}

bool runner_parse_jit_mode(Str mode, JitMode* jit) {
  if (!jit_mode_parse(mode, jit)) {
    std::println(stderr, "invalid --jit mode, expected off, on, or auto");
    return false;
  }
  return true;
}

RunnerArgResult runner_parse_args(int argc, char** argv,
                                  RunnerArgParser* parser) {
  CommonOptions* options = parser->options;
  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      if (parser->usage) {
        parser->usage(argv[0]);
      }
      return RunnerArgResult::Help;
    }
    if (parser->extra) {
      RunnerArgExtra extra =
          parser->extra(argc, argv, &i, parser->extra_ctx);
      if (extra == RunnerArgExtra::Error) {
        return RunnerArgResult::Error;
      }
      if (extra == RunnerArgExtra::Handled) {
        continue;
      }
    }
    if (parser->allow_bios && arg == "--bios") {
      if (i + 1 >= argc) {
        std::println(stderr, "--bios requires a path");
        return RunnerArgResult::Error;
      }
      options->bios = argv[++i];
    } else if (arg == "--manifest") {
      if (i + 1 >= argc) {
        std::println(stderr, "--manifest requires a path");
        return RunnerArgResult::Error;
      }
      options->manifest = argv[++i];
    } else if (arg == "--budget") {
      if (i + 1 >= argc) {
        if (!parser->silent_missing_budget) {
          std::println(stderr,
                       "invalid --budget value, expected a non-negative integer");
        }
        return RunnerArgResult::Error;
      }
      if (!runner_parse_budget(str_from_cstr(argv[++i]), &options->budget)) {
        return RunnerArgResult::Error;
      }
    } else if (arg == "--jit") {
      if (i + 1 >= argc) {
        std::println(stderr, "--jit requires a mode (off, on, or auto)");
        return RunnerArgResult::Error;
      }
      if (!runner_parse_jit_mode(str_from_cstr(argv[++i]), parser->jit)) {
        return RunnerArgResult::Error;
      }
    } else if (arg.starts_with("--")) {
      std::println(stderr, "unknown option: {}", arg);
      if (parser->unknown_prints_usage && parser->usage) {
        parser->usage(argv[0]);
      }
      return RunnerArgResult::Error;
    } else if (!runner_name_add(&options->names, str_from_cstr(argv[i]))) {
      std::println(stderr, "too many test names");
      return RunnerArgResult::Error;
    }
  }
  if (parser->require_bios && !options->bios) {
    std::println(stderr, "missing --bios");
    if (parser->usage) {
      parser->usage(argv[0]);
    }
    return RunnerArgResult::Error;
  }
  return RunnerArgResult::Continue;
}

bool runner_parse_budget(Str text, u32* budget) {
  if (!parse_u32(text, budget)) {
    std::println(stderr,
                 "invalid --budget value, expected a non-negative integer");
    return false;
  }
  return true;
}

bool runner_read_bios(Arena* arena, char const* path, Str* out) {
  if (!file_read(arena, str_from_cstr(path), out)) {
    std::println(stderr, "could not read BIOS: {}", path);
    return false;
  }
  if (out->len != (iz)BUS_BIOS_SIZE) {
    std::println(stderr, "invalid BIOS size: expected {}, got {}",
                 (iz)BUS_BIOS_SIZE, out->len);
    return false;
  }
  return true;
}

void runner_run_machine_budget(Machine* machine, u32 budget) {
  u64 start = machine->cpu.cycles_total;
  while (machine->cpu.cycles_total - start < budget) {
    u64 remaining = budget - (machine->cpu.cycles_total - start);
    machine_run(machine, remaining, false);
    if (machine_watch_contains(machine, machine->cpu.pc)) {
      machine_ack_watch(machine);
    }
  }
}

void runner_print_summary(iz ran, iz passed, iz failed) {
  std::println("summary: {} ran, {} passed, {} failed", ran, passed, failed);
}
