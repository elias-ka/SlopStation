#pragma once

#include "base.h"
#include "sideload.h"
#include "tty.h"

struct Machine;

// Emulated-cycle budget. Tests stop at the completion marker or this budget,
// whichever comes first.
inline constexpr u32 HARNESS_DEFAULT_BUDGET = SIDELOAD_BOOT_BUDGET;
inline constexpr iz HARNESS_MANIFEST_ENTRIES = 64;

// Used when a manifest entry does not declare its own completion marker.
inline constexpr Str HARNESS_DEFAULT_MARKER = "Done.";

struct TestEntry {
  Str name;
  Str exe_path;
  Str log_path;
  Str completion_marker;
};

struct TestManifest {
  TestEntry entries[HARNESS_MANIFEST_ENTRIES];
  iz count;
};

struct TestResult {
  bool passed;
  bool load_error;
  bool boot_error;
  bool timeout;
  bool output_mismatch;
  Str mismatch;
};

struct TestHarness {
  Arena* arena;
  Machine* machine;
  Tty tty{};
  u32 cycle_budget;

  // Completion scan position, advanced by tty_contains_from so polling does
  // not rescan captured output.
  iz completion_cursor{};
};

[[nodiscard]] bool manifest_load(TestManifest* manifest, Str manifest_data);

// Directory portion of a path, without the trailing separator.
Str path_dir(Str path);

bool harness_boot_bios(TestHarness* harness);
bool harness_check_output(Tty* tty, Str expected, Str* mismatch);
[[nodiscard]] TestResult harness_run_test(TestHarness* harness,
                                          TestEntry const* entry);
