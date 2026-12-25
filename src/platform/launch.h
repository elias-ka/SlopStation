#pragma once

#include "base.h"
#include "disc.h"
#include "options.h"
#include "pad.h"
#include "spu.h"
#include "trace_dev.h"

struct DebugServer;
struct Machine;

// Host callbacks the frontend supplies before the machine exists.
struct LaunchHost {
  PadInputFn pad_input = nullptr;
  void* pad_input_ctx = nullptr;
  PadOutputFn pad_output = nullptr;
  void* pad_output_ctx = nullptr;
  SpuAudioSink* audio_sink = nullptr;
};

// Everything the session needs to run: BIOS, disc, EXE, machine, and the
// debug/trace endpoints. The frontend keeps this alive for the whole run.
struct Launch {
  Arena* persistent = nullptr;
  Disc disc{};
  Machine* machine = nullptr;
  DebugServer* debug = nullptr;
  TraceDev trace_dev{};

  Str exe_data;
  Str title;
  bool sideload_pending = false;
  // True when this launch boots the BIOS before sideloading the EXE, so a
  // reset can re-arm the sideload while a resume must not.
  bool sideload_boot = false;

  // First failure message, owned by `persistent`. Empty on success. The
  // windowed shell shows it; the CLI has already printed it to stderr.
  Str error;
};

// Loads the BIOS, disc, and EXE, builds the machine, starts the debug server,
// and opens the requested traces. Returns false after printing a diagnostic;
// the caller must still call launch_finish.
[[nodiscard]] bool launch_prepare(Options const& options,
                                  LaunchHost const& host, Launch* launch);

// Stops traces and the debug server, saves the cards, unmaps the disc, and
// destroys the persistent arena. Safe after a failed prepare.
void launch_finish(Launch* launch);
