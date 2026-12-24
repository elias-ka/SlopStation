#include "base.h"
#include "launch.h"
#include "log.h"
#include "options.h"
#include "session.h"

#include <cstdio>
#include <print>

static constexpr iz BIOS_PATH_BUFFER_SIZE = 1024;

static Str prompt_bios_path(char* buffer, iz capacity) {
  std::print("BIOS path: ");
  std::fflush(stdout);
  if (!std::fgets(buffer, (int)capacity, stdin)) {
    return {};
  }
  return str_trim(str_from_cstr(buffer));
}

static bool always_continue(void*) { return true; }

int main(int argc, char** argv) {
  if (options_version_requested(argc, argv)) {
    options_print_version(FrontendKind::Cli);
    return 0;
  }

  slop::log::init(slop::log::Level::Info);
  DEFER({ slop::log::shutdown(); });
  LOG_INFO(Host, "slopstation_cli started");

  Options options;
  int parsed = options_parse(argc, argv, FrontendKind::Cli, &options);
  if (parsed > 0) {
    return 0;
  }
  if (parsed < 0) {
    return 1;
  }

  char bios_buffer[BIOS_PATH_BUFFER_SIZE] = {};
  if (options.bios.len == 0 && options.exe.len == 0 && options.cd.len == 0) {
    options.bios = prompt_bios_path(bios_buffer, (iz)sizeof(bios_buffer));
    if (options.bios.len == 0) {
      LOG_ERROR(Host, "no BIOS path provided");
      return 1;
    }
  }

  Launch launch{};
  DEFER({ launch_finish(&launch); });
  if (!launch_prepare(options, LaunchHost{}, &launch)) {
    return 1;
  }

  // The scheduled run stops at the BIOS TTY call sites, so the poller sees
  // every write without single-stepping the whole boot.
  SessionConfig config{
      .machine = launch.machine,
      .debug = launch.debug,
      .host =
          {
              .should_continue = always_continue,
              .flush_chunks = true,
          },
      .exe_data = launch.exe_data,
      .sideload_pending = launch.sideload_pending,
      .precise = options.precise,
      .break_at_entry = options.break_at_entry,
      .tag_dump_path = options.tag_dump,
      .tag_dump_field = options.trace_field,
  };

  SessionResult result = session_run(config);
  return result.ok ? 0 : 1;
}
