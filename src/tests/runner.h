#pragma once

#include "base.h"
#include "jit_mode.h"

// Shared command-line and manifest helpers for the runners.

inline constexpr iz RUNNER_MAX_NAMES = 32;

struct NameList {
  Str names[RUNNER_MAX_NAMES];
  iz count = 0;
};

struct CommonOptions {
  char const* bios = nullptr;
  char const* manifest = nullptr;
  u32 budget = 0;
  NameList names{};
};

struct Machine;

[[nodiscard]] bool runner_name_add(NameList* list, Str name);
[[nodiscard]] bool runner_name_selected(Str name, NameList const* list);

// Splits a trimmed manifest line at '|', trimming each field. Returns the
// number of fields written, up to `capacity`. A trailing separator produces an
// empty final field.
iz split_fields(Str line, Str* fields, iz capacity);

// Advances `rest` past blank and '#' comment lines and splits the next data
// line with split_fields(). Returns 0 when the manifest has no data lines left.
iz runner_manifest_fields(Str* rest, Str* fields, iz capacity);

// Shared manifest row loop. `parse` validates and fills one entry; the row
// count check and capacity limit live here so every runner preserves them.
template <typename Entry, iz N, typename Parse>
[[nodiscard]] bool runner_manifest_load(Str data, Entry (&entries)[N],
                                        iz* count, Parse parse) {
  *count = 0;
  Str rest = data;
  while (true) {
    Str fields[8] = {};
    iz field_count = runner_manifest_fields(&rest, fields, (iz)countof(fields));
    if (field_count == 0) {
      break;
    }
    if (*count >= N) {
      return false;
    }
    if (!parse(fields, field_count, &entries[*count])) {
      return false;
    }
    (*count)++;
  }
  return true;
}

// Parses one of the runner CLI value arguments, printing the shared diagnostic
// on failure.
[[nodiscard]] bool runner_parse_budget(Str text, u32* budget);
[[nodiscard]] bool runner_parse_jit_mode(Str text, JitMode* jit);

enum class RunnerArgResult : u8 {
  Continue,
  Help,
  Error,
};

enum class RunnerArgExtra : u8 {
  Unhandled,
  Handled,
  Error,
};

using RunnerUsageFn = void (*)(char const* program);
using RunnerExtraArgFn = RunnerArgExtra (*)(int argc, char** argv, int* index,
                                            void* ctx);

struct RunnerArgParser {
  CommonOptions* options;
  JitMode* jit;
  RunnerUsageFn usage = nullptr;
  RunnerExtraArgFn extra = nullptr;
  void* extra_ctx = nullptr;
  bool allow_bios = false;
  bool require_bios = false;
  bool unknown_prints_usage = false;
  bool silent_missing_budget = false;
};

// Shared runner command-line loop for the common --bios/--manifest/--budget/
// --jit/--help options and positional test names. Runner-specific flags go
// through `extra`.
[[nodiscard]] RunnerArgResult runner_parse_args(int argc, char** argv,
                                                RunnerArgParser* parser);

// Creates and installs the JIT backend for JitMode::On or Auto when available;
// Auto falls back to the interpreter. Returns false only when On cannot be met.
[[nodiscard]] bool runner_enable_jit(Machine* machine, JitMode jit);

// Reads and validates the 512 KiB BIOS image for runners that boot the BIOS.
[[nodiscard]] bool runner_read_bios(Arena* arena, char const* path, Str* out);

// Runs the scheduled machine for up to `budget` cycles, acknowledging watch
// points between slices.
void runner_run_machine_budget(Machine* machine, u32 budget);

void runner_print_summary(iz ran, iz passed, iz failed);
