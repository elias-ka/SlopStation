#include "test_harness.h"

#include "machine.h"
#include "runner.h"
#include "sideload.h"

namespace {

constexpr iz MANIFEST_FIELDS = 8;
constexpr iz MANIFEST_MIN_FIELDS = 3;
constexpr iz MANIFEST_MAX_FIELDS = 4;
constexpr iz MANIFEST_COMPLETION_FIELD = 3;
constexpr char OUTPUT_FORBIDDEN_PREFIX = '!';
constexpr char OUTPUT_LITERAL_PREFIX = '%';

bool is_path_separator(char c) { return c == '/' || c == '\\'; }

// Advances toward the harness cycle budget and polls the BIOS TTY after one
// scheduled slice. Returns false once the budget is exhausted.
bool harness_run_slice(TestHarness* harness, u64 start) {
  u64 elapsed = harness->machine->cpu.cycles_total - start;
  if (elapsed >= harness->cycle_budget) {
    return false;
  }
  machine_run(harness->machine, harness->cycle_budget - elapsed, false);
  tty_poll_bios(&harness->tty, &harness->machine->cpu);
  return true;
}

// Trims one expected-output line and removes its '!' forbidden or '%' literal
// prefix. Returns an empty view for blank and comment lines.
Str output_pattern(Str line, bool* required) {
  Str text = str_trim(line);
  *required = true;
  if (text.len == 0 || text.data[0] == '#') {
    return {};
  }
  if (text.data[0] == OUTPUT_FORBIDDEN_PREFIX) {
    *required = false;
    text = str_trim_left(str_cut_head(text, 1));
  } else if (text.data[0] == OUTPUT_LITERAL_PREFIX) {
    text = str_trim_left(str_cut_head(text, 1));
  }
  return text;
}

} // namespace

Str path_dir(Str path) {
  iz i = path.len;
  while (i > 0 && !is_path_separator(path.data[i - 1])) {
    i--;
  }
  if (i > 0) {
    i--;
  }
  return str_take_head(path, i);
}

bool manifest_load(TestManifest* manifest, Str manifest_data) {
  manifest->count = 0;
  Str rest = manifest_data;
  while (true) {
    Str fields[MANIFEST_FIELDS];
    iz count = runner_manifest_fields(&rest, fields, MANIFEST_FIELDS);
    if (count == 0) {
      break;
    }
    if (count < MANIFEST_MIN_FIELDS || count > MANIFEST_MAX_FIELDS) {
      return false;
    }

    TestEntry entry{
        .name = fields[0],
        .exe_path = fields[1],
        .log_path = fields[2],
        .completion_marker = count > MANIFEST_COMPLETION_FIELD
                                 ? fields[MANIFEST_COMPLETION_FIELD]
                                 : HARNESS_DEFAULT_MARKER,
    };
    if (!entry.name.len || !entry.exe_path.len || !entry.log_path.len ||
        !entry.completion_marker.len) {
      return false;
    }
    if (manifest->count >= HARNESS_MANIFEST_ENTRIES) {
      return false;
    }
    manifest->entries[manifest->count++] = entry;
  }
  return true;
}

bool harness_boot_bios(TestHarness* harness) {
  Machine* machine = harness->machine;
  if (sideload_at_hook(machine->cpu.pc)) {
    return true;
  }

  u64 start = machine->cpu.cycles_total;
  while (harness_run_slice(harness, start)) {
    if (sideload_at_hook(machine->cpu.pc)) {
      return true;
    }
    // The scheduled run stops before an observation PC. After the poller
    // has seen it, let the next run execute that instruction.
    if (machine_watch_contains(machine, machine->cpu.pc)) {
      machine_ack_watch(machine);
    }
  }
  return false;
}

bool harness_check_output(Tty* tty, Str expected, Str* mismatch) {
  if (tty->overflow) {
    return false;
  }

  Str actual = tty_str(tty);
  Str rest = expected;
  while (rest.len > 0) {
    Cut line = str_cut(rest, '\n');
    rest = line.tail;
    bool required = true;
    Str text = output_pattern(line.head, &required);
    if (text.len == 0) {
      continue;
    }
    bool found = str_contains(actual, text);
    if (found != required) {
      *mismatch = text;
      return false;
    }
  }
  return true;
}

TestResult harness_run_test(TestHarness* harness, TestEntry const* entry) {
  TestResult result{};
  tty_reset(&harness->tty);
  machine_reset(harness->machine);

  if (!harness_boot_bios(harness)) {
    result.boot_error = true;
    return result;
  }

  Str exe_data;
  if (!file_read(harness->arena, entry->exe_path, &exe_data)) {
    result.load_error = true;
    return result;
  }

  SlopExe exe;
  if (!slop_exe_load(harness->machine, exe_data, &exe)) {
    result.load_error = true;
    return result;
  }

  harness->completion_cursor = 0;
  u64 start = harness->machine->cpu.cycles_total;
  while (true) {
    if (!harness_run_slice(harness, start)) {
      result.timeout = true;
      return result;
    }
    if (tty_contains_from(&harness->tty, entry->completion_marker,
                          &harness->completion_cursor)) {
      break;
    }
    if (machine_watch_contains(harness->machine, harness->machine->cpu.pc)) {
      machine_ack_watch(harness->machine);
    }
  }

  Str expected;
  if (!file_read(harness->arena, entry->log_path, &expected)) {
    result.load_error = true;
    return result;
  }

  Str mismatch;
  if (!harness_check_output(&harness->tty, expected, &mismatch)) {
    result.output_mismatch = true;
    return result;
  }

  result.passed = true;
  return result;
}
