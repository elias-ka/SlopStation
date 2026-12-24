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
  if (mode == "off") {
    *jit = JitMode::Off;
  } else if (mode == "on") {
    *jit = JitMode::On;
  } else if (mode == "auto") {
    *jit = JitMode::Auto;
  } else {
    std::println(stderr, "invalid --jit mode, expected off, on, or auto");
    return false;
  }
  return true;
}

bool runner_parse_budget(Str text, u32* budget) {
  if (!parse_u32(text, budget)) {
    std::println(stderr,
                 "invalid --budget value, expected a non-negative integer");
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
