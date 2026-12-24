#include "options.h"

#include "parse.h"
#include "slopstation/version.h"

#include <cstdio>
#include <print>
#include <string_view>

static constexpr u32 SCALE_MAX = 8;
static constexpr u32 TRACE_FIELD_MAX = 0xFFFF;

static constexpr char const* COMMON_USAGE =
    "[--precise] [--no-cache] [--fast-boot] [--no-fast-boot] "
    "[--jit MODE] [--fastmem MODE] [--trace-cd] [--trace-gpu PATH] "
    "[--tag-dump PATH] [--trace-field N] "
    "[--trace-dev PATH] [--debug-server [ADDR:]PORT] "
    "[--debug-json [ADDR:]PORT] [--debug-wait] [--break-at-entry] "
    "[--cd PATH] [--card0 PATH] [--card1 PATH] [--exe PATH] "
    "[--version] [--region MODE] [BIOS path]";

static bool is_version_flag(std::string_view arg) {
  return arg == "--version" || arg == "-V";
}

static bool is_help_flag(std::string_view arg) {
  return arg == "--help" || arg == "-h";
}

static char const* take_value(int argc, char** argv, int* index,
                              char const* option, char const* requirement) {
  if (*index + 1 >= argc) {
    std::println(stderr, "{} requires {}", option, requirement);
    return nullptr;
  }
  return argv[++(*index)];
}

// Returns 0 for off, 1 for on, 2 for auto, or -1 for an unknown mode name.
static int parse_mode_name(std::string_view mode) {
  if (mode == "off") {
    return 0;
  }
  if (mode == "on") {
    return 1;
  }
  if (mode == "auto") {
    return 2;
  }
  return -1;
}

static bool parse_scale(char const* text, u32* out) {
  return parse_u32_range(str_from_cstr(text), 0, SCALE_MAX, out);
}

bool options_version_requested(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    if (is_version_flag(argv[i])) {
      return true;
    }
  }
  return false;
}

char const* options_version_string() {
  return SLOP_VERSION;
}

void options_print_version(FrontendKind frontend) {
  char const* program =
      frontend == FrontendKind::App ? "slopstation" : "slopstation_cli";
  std::println("{} {}", program, options_version_string());
}

static void print_help(char const* program, bool app) {
  if (app) {
    std::println("Usage: {} [--no-audio] [--audio-stats] [--scale N] {}",
                 program, COMMON_USAGE);
    std::println("  --no-audio     run without opening an audio device");
    std::println("  --audio-stats  print host audio queue health when the "
                 "window closes");
    std::println(
        "  --scale N      size the window for this run: 0 = largest whole "
        "multiple "
        "that fits, 1-8 explicit (default 2; overrides the saved window size)");
    std::println(
        "  --vsync        present waits for the display refresh (default; see "
        "--no-vsync)");
    std::println("  --no-vsync     present without waiting for the refresh "
                 "(lower latency, "
                 "may tear)");
  } else {
    std::println("Usage: {} {}", program, COMMON_USAGE);
  }
  std::println(
      "  --precise      single-step instead of the scheduled block path");
  std::println("  --no-cache     scheduled path without the block cache");
  std::println(
      "  --jit MODE     host code generation: off, on, or auto (default auto)");
  std::println(
      "  --fastmem MODE guest memory window: off, on, or auto (default auto)");
  std::println("  --fast-boot    skip the BIOS shell, logo, and license screen "
               "on disc boot");
  std::println("  --no-fast-boot keep the full BIOS shell boot (default)");
  std::println("  --cd PATH      mount a disc image (.cue, .bin, or .iso)");
  std::println(
      "  --card0 PATH   load/save a 128 KiB memory-card image in port 1");
  std::println(
      "  --card1 PATH   load/save a 128 KiB memory-card image in port 2");
  std::println("  --region MODE  console region: auto, america, europe, or "
               "japan (default auto)");
  std::println("  --trace-cd     log CD-ROM commands, responses, and sectors");
  std::println("  --trace-gpu PATH  log GP0 commands and tag written pixels");
  std::println("  --tag-dump PATH   dump the pixel tags and VRAM of one field");
  std::println("  --trace-dev PATH  log device register accesses and hot PCs "
               "for one field");
  std::println("  --trace-field N   field to dump (default 0)");
  std::println(
      "  --debug-server [ADDR:]PORT  listen for a GDB/LLDB remote client");
  std::println("  --debug-json [ADDR:]PORT    listen for the slopstation_dbg "
               "agent client");
  std::println(
      "  --debug-wait   hold the machine until the first debugger connects");
  std::println("  --break-at-entry  stop at the loaded PS-EXE/disc entry");
  std::println("  --exe PATH     load a PS-EXE instead of the shell (boots the "
               "BIOS first when a "
               "BIOS path is given)");
  std::println("  --version      print the version and exit");
}

// Returns 1 when help was printed, -1 on error, and 0 to continue.
int options_parse(int argc, char** argv, FrontendKind frontend,
                  Options* options) {
  bool app = frontend == FrontendKind::App;
  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (is_help_flag(arg)) {
      print_help(argv[0], app);
      return 1;
    }
    if (is_version_flag(arg)) {
      options_print_version(frontend);
      return 1;
    }
    if (arg == "--no-audio" && app) {
      options->no_audio = true;
    } else if (arg == "--audio-stats" && app) {
      options->audio_stats = true;
    } else if (arg == "--vsync" && app) {
      options->vsync = true;
    } else if (arg == "--no-vsync" && app) {
      options->vsync = false;
    } else if (arg == "--precise") {
      options->precise = true;
    } else if (arg == "--no-cache") {
      options->no_cache = true;
    } else if (arg == "--fast-boot") {
      options->fast_boot = true;
    } else if (arg == "--no-fast-boot") {
      options->fast_boot = false;
    } else if (arg == "--jit") {
      char const* value = take_value(argc, argv, &i, "--jit",
                                     "a mode (off, on, or auto)");
      if (!value) {
        return -1;
      }
      int mode = parse_mode_name(value);
      if (mode < 0) {
        std::println(stderr, "invalid --jit mode, expected off, on, or auto");
        return -1;
      }
      options->jit = mode == 0 ? JitMode::Off
                               : (mode == 1 ? JitMode::On : JitMode::Auto);
    } else if (arg == "--fastmem") {
      char const* value = take_value(argc, argv, &i, "--fastmem",
                                     "a mode (off, on, or auto)");
      if (!value) {
        return -1;
      }
      int mode = parse_mode_name(value);
      if (mode < 0) {
        std::println(stderr,
                     "invalid --fastmem mode, expected off, on, or auto");
        return -1;
      }
      options->fastmem = mode == 0 ? FastmemMode::Off
                                   : (mode == 1 ? FastmemMode::On
                                                : FastmemMode::Auto);
    } else if (arg == "--trace-cd") {
      options->trace_cd = true;
    } else if (arg == "--trace-gpu") {
      char const* value = take_value(argc, argv, &i, "--trace-gpu", "a path");
      if (!value) {
        return -1;
      }
      options->trace_gpu = str_from_cstr(value);
    } else if (arg == "--tag-dump") {
      char const* value = take_value(argc, argv, &i, "--tag-dump", "a path");
      if (!value) {
        return -1;
      }
      options->tag_dump = str_from_cstr(value);
    } else if (arg == "--trace-dev") {
      char const* value = take_value(argc, argv, &i, "--trace-dev", "a path");
      if (!value) {
        return -1;
      }
      options->trace_dev = str_from_cstr(value);
    } else if (arg == "--debug-server") {
      char const* value =
          take_value(argc, argv, &i, "--debug-server", "[ADDR:]PORT");
      if (!value) {
        return -1;
      }
      if (options->debug_server.len > 0) {
        std::println(stderr, "only one debug endpoint can be enabled per run");
        return -1;
      }
      options->debug_server = str_from_cstr(value);
    } else if (arg == "--debug-json") {
      char const* value =
          take_value(argc, argv, &i, "--debug-json", "[ADDR:]PORT");
      if (!value) {
        return -1;
      }
      if (options->debug_server.len > 0) {
        std::println(stderr, "only one debug endpoint can be enabled per run");
        return -1;
      }
      options->debug_server = str_from_cstr(value);
      options->debug_json = true;
    } else if (arg == "--debug-wait") {
      options->debug_wait = true;
    } else if (arg == "--break-at-entry") {
      options->break_at_entry = true;
    } else if (arg == "--trace-field") {
      if (i + 1 >= argc ||
          !parse_u32_range(str_from_cstr(argv[++i]), 0, TRACE_FIELD_MAX,
                           &options->trace_field)) {
        std::println(stderr,
                     "invalid --trace-field value, expected a field number");
        return -1;
      }
    } else if (app && arg == "--scale") {
      if (i + 1 >= argc || !parse_scale(argv[++i], &options->scale)) {
        std::println(stderr, "invalid --scale value, expected 0-8");
        return -1;
      }
      options->scale_set = true;
    } else if (arg == "--exe") {
      char const* value = take_value(argc, argv, &i, "--exe", "a path");
      if (!value) {
        return -1;
      }
      options->exe = str_from_cstr(value);
    } else if (arg == "--cd") {
      char const* value = take_value(argc, argv, &i, "--cd", "a path");
      if (!value) {
        return -1;
      }
      options->cd = str_from_cstr(value);
    } else if (arg == "--card0" || arg == "--card1") {
      char const* option = argv[i];
      char const* value = take_value(argc, argv, &i, option, "a path");
      if (!value) {
        return -1;
      }
      Str* target = arg == "--card0" ? &options->card0 : &options->card1;
      *target = str_from_cstr(value);
    } else if (arg == "--region") {
      char const* value = take_value(
          argc, argv, &i, "--region", "a mode (auto, america, europe, or japan)");
      if (!value) {
        return -1;
      }
      std::string_view mode = value;
      if (mode == "auto") {
        options->region_set = false;
      } else if (mode == "america") {
        options->region = ConsoleRegion::America;
        options->region_set = true;
      } else if (mode == "europe") {
        options->region = ConsoleRegion::Europe;
        options->region_set = true;
      } else if (mode == "japan") {
        options->region = ConsoleRegion::Japan;
        options->region_set = true;
      } else {
        std::println(
            stderr,
            "invalid --region mode, expected auto, america, europe, or japan");
        return -1;
      }
    } else if (arg.starts_with("--")) {
      std::println(stderr, "unknown option: {}", arg);
      return -1;
    } else if (options->bios.len == 0) {
      options->bios = str_from_cstr(argv[i]);
    } else {
      std::println(stderr, "unexpected argument: {}", arg);
      return -1;
    }
  }
  return 0;
}