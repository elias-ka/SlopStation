#pragma once

#include "base.h"
#include "fastmem_mode.h"
#include "jit_mode.h"
#include "region.h"

inline constexpr u32 OPTIONS_SCALE_MAX = 8;

// Parsed command-line options shared by the headless CLI and the windowed
// application. Callers choose which frontend's option set is accepted.
struct Options {
  Str bios;
  Str exe;
  Str cd;
  Str card0;
  Str card1;
  ConsoleRegion region = ConsoleRegion::America;
  bool region_set = false;
  u32 scale =
      2; // 2 = base image x2; 0 = largest whole multiple that fits the desktop
  bool scale_set = false; // --scale was given: sizes this run's window,
                          // overriding saved geometry
  // Saved windowed geometry from slopstation.ini. Only meaningful when
  // window_geometry_set.
  s32 window_x = 0;
  s32 window_y = 0;
  u32 window_width = 0;
  u32 window_height = 0;
  bool window_geometry_set = false;
  bool no_audio = false;
  bool audio_stats = false;
  bool precise = false;
  bool no_cache = false;
  bool fast_boot = false;
  JitMode jit = JitMode::Auto;
  FastmemMode fastmem = FastmemMode::Auto;
  // Window presentation choices that live only in the application.
  bool fullscreen = false;
  bool vsync = true; // present waits for the display refresh (disable for
                     // lowest latency)
  u32 volume = 100;  // percent
  // Saved gamepad identities assigned to controller ports 1 and 2; empty means
  // automatic assignment. `rumble_enabled` is the host motor toggle.
  Str controller[2];
  bool rumble_enabled = true;
  bool trace_cd = false;
  Str trace_gpu;
  Str trace_dev;
  Str tag_dump;
  u32 trace_field = 0;
  Str debug_server;
  bool debug_json = false;
  bool debug_wait = false;
  bool break_at_entry = false;
};

enum class FrontendKind {
  Cli,
  App,
};

// Returns 1 when help was printed, -1 on error, and 0 to continue.
int options_parse(int argc, char** argv, FrontendKind frontend,
                  Options* options);

// True when the command line asks for the version. Frontends check this before
// reading the settings file so `--version` has no side effects.
bool options_version_requested(int argc, char** argv);

// The build version baked into the generated version header.
char const* options_version_string();

// Prints "<program> <version>" for the frontend that asked.
void options_print_version(FrontendKind frontend);
