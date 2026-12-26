#pragma once

#include "base.h"
#include "pad.h"
#include "spu.h"

// Host window and presenter. SDL is confined to frontend_sdl.cpp; this header
// includes only core headers so no slopstation_base source can depend on the
// platform layer.
struct Frontend;
struct Gpu;

// A saved windowed placement, in SDL window coordinates. `has_geometry` is
// false when no placement was saved; x/y are only meaningful with it.
struct FrontendWindowPlacement {
  bool has_geometry = false;
  s32 x = 0;
  s32 y = 0;
  u32 width = 0;
  u32 height = 0;
};

// Saved gamepad and rumble choices applied when the frontend opens devices.
// Strings are arena-owned views copied into the frontend's arena.
struct FrontendControllerConfig {
  Str saved_identity[2];
  bool rumble_enabled = true;
};

// Creates the window and streaming texture. Prints the SDL error and returns
// null if initialization fails. The window exists before a machine does, so
// initial sizing uses the default 320x240 base image. When `saved` holds a
// geometry and `scale_requested` is false it is reused (validated against the
// connected displays); otherwise the window opens at `scale` whole multiples
// of the base image (0 = the largest multiple that fits, reduced to fit).
// `title` is the game title shown after the `SlopStation <version> | ` prefix
// (or no suffix when empty). When `sink` is supplied its push target is installed; the
// audio device itself opens on the first frontend_set_audio_enabled(true) so
// `--no-audio` runs never create a device. Everything the frontend owns is
// allocated from `arena`, which must outlive the frontend value.
Frontend* frontend_create(Arena* arena, u32 scale, bool scale_requested,
                          FrontendWindowPlacement const* saved, Str title,
                          SpuAudioSink* sink,
                          FrontendControllerConfig const& controllers);

// Copies the last windowed placement (fullscreen, minimized, and maximized
// sizes never replace it) into `out`.
void frontend_window_geometry(Frontend* frontend, FrontendWindowPlacement* out);

// Returns and clears whether the user moved or resized the windowed window.
// Programmatic sizes from --scale or the menu do not set this flag.
bool frontend_consume_user_geometry_changed(Frontend* frontend);

// Whole multiples of the current base image: `current` is what the window
// currently shows (at least 1), and `limit` is the largest multiple that fits
// the primary display's usable bounds.
struct FrontendScaleRange {
  u32 current = 1;
  u32 limit = 1;
};

FrontendScaleRange frontend_scale_range(Frontend* frontend);

void frontend_destroy(Frontend* frontend);

// Emulation worker. The worker owns the machine, audio output, and frame
// capture; the main thread owns the window, events, and presentation.
using FrontendWorkerFn = int (*)(void*);

// Starts the worker and marks the frontend running. Returns false if the thread
// could not be created.
bool frontend_start_worker(Frontend* frontend, FrontendWorkerFn fn, void* data);

// Clears the run flag and joins the worker. Bounded by one field period.
void frontend_stop_worker(Frontend* frontend);

bool frontend_running(Frontend* frontend);
bool frontend_failed(Frontend* frontend);

// Marks the session failed and wakes the main thread so it can stop.
void frontend_fail(Frontend* frontend);

// Worker-side: converts the current display rectangle and publishes it for the
// main thread. Reads the GPU, so it must run on the machine's thread.
void frontend_capture(Frontend* frontend);

// Main-thread: waits for and drains events, updates the controller snapshot.
// Returns false when the window should close.
bool frontend_wait(Frontend* frontend);

// Main-thread: uploads and presents the newest published frame, or redraws
// the shell after drained events. Skips the vsync-blocking present entirely
// when nothing new was published and no event needs a redraw. Returns false
// when the window is minimized.
bool frontend_present(Frontend* frontend);

// Main-thread: marks the window as needing a present on the next iteration,
// for state changes that produce no SDL event.
void frontend_invalidate(Frontend* frontend);

// Monotonic host time in nanoseconds. Used to anchor a field deadline before
// the emulated field runs.
u64 frontend_now_ns();

// Latest sampled state for one SIO0 port, safe to read from the worker thread.
PadState frontend_pad_state(Frontend* frontend, u32 port);

// Worker-side: publishes the emulated pad's mode and motor output for the
// main thread to apply to the assigned gamepad and show in the shell.
void frontend_pad_output(Frontend* frontend, u32 port, PadOutput output);

// Main-thread controller queries and controls. Device handles are stable only
// while the device stays connected. Names and identities are arena-owned.
inline constexpr u32 FRONTEND_GAMEPAD_LIMIT = 8;

struct FrontendGamepadInfo {
  u32 device;
  Str name;
  Str identity;
  s32 port; // -1 when not assigned to either controller port
};

u32 frontend_gamepad_list(Frontend* frontend, FrontendGamepadInfo* out,
                          u32 capacity);

// Assigns a connected device to port 0/1 or -1 to leave it unassigned. Moving
// a device already assigned to the other port swaps the two assignments; a
// device selected for an occupied port replaces the previous occupant, which
// becomes unassigned. Applying a choice persists the identity for that port.
bool frontend_assign_gamepad(Frontend* frontend, u32 device, s32 port);

struct FrontendPadStatus {
  bool analog = false;
  bool mode_locked = false;
};

// Main-thread view of the emulated pad's current mode and lock state.
bool frontend_pad_status(Frontend* frontend, u32 port,
                         FrontendPadStatus* status);

// Equivalent to pressing the Analog button on the given port's pad.
void frontend_pad_request_analog(Frontend* frontend, u32 port);

// Enables or disables host rumble; disabling stops assigned motors at once.
void frontend_set_rumble_enabled(Frontend* frontend, bool enabled);

// Stops all assigned gamepads' motors without discarding the pad's output
// snapshot (used when pausing so a later resume follows the emulated motors).
void frontend_stop_rumble(Frontend* frontend);

// Clears the published pad mode/output and stops rumble (used when a machine
// or session is released so a new boot starts from the power-on state).
void frontend_reset_pad_feedback(Frontend* frontend);

// Attaches the machine's GPU for frame capture. `gpu` must stay valid until the
// next call; the frontend only reads it, from the worker thread.
void frontend_set_gpu(Frontend* frontend, Gpu const* gpu);

// Sets the window title to `SlopStation <version>` or
// `SlopStation <version> | <title>`.
void frontend_set_title(Frontend* frontend, Str title);

// Stops or resumes the audio device without closing it. Pausing keeps the
// queued cushion so the next resume starts without an underrun.
void frontend_audio_pause(Frontend* frontend);
void frontend_audio_resume(Frontend* frontend);

// Opens the audio device on demand when audio is enabled at runtime. Disabling
// keeps the device open and relies on the volume gain (0 = muted).
void frontend_set_audio_enabled(Frontend* frontend, bool enabled);
bool frontend_audio_active(Frontend* frontend);

// Drops the last presented picture so the next frame starts from a blank
// window. Used when the game returns to the launcher.
void frontend_clear_content(Frontend* frontend);

// One-shot resize of the window to `scale` whole multiples of the current
// base image. Scale 0 picks the largest multiple that fits the desktop, and
// an explicit scale is reduced when it would not fit. The result is a
// placement like any other; nothing re-applies `scale` afterwards.
void frontend_set_scale(Frontend* frontend, u32 scale);

// Toggles the window between fullscreen and windowed.
void frontend_set_fullscreen(Frontend* frontend, bool enabled);

// Sets whether presenting waits for the display refresh. Off lowers latency
// at the cost of possible tearing. Applies to the next present.
void frontend_set_vsync(Frontend* frontend, bool enabled);

// Sets the output gain from a percentage (0-100).
void frontend_set_volume(Frontend* frontend, u32 volume);

// One entry of a host file dialog's filter list. `pattern` is a semicolon
// separated extension list without dots or wildcards, for example
// "cue;iso;bin", or "*" for every file.
struct FrontendFileFilter {
  char const* name;
  char const* pattern;
};

// Shows the host's open-file dialog. `on_file` runs on the main thread with an
// absolute path when the user confirms, and with an empty path on cancel or
// failure.
void frontend_open_file_dialog(Frontend* frontend, char const* title,
                               FrontendFileFilter const* filters,
                               u32 filter_count,
                               void (*on_file)(void*, Str path), void* ctx);

// Registers a handler for files dropped on the window. `on_drop` runs on the
// main thread with the dropped path.
void frontend_set_drop_handler(Frontend* frontend,
                               void (*on_drop)(void*, Str path), void* ctx);

// Sleeps until the given host deadline. Returns immediately when the deadline
// has already passed, so a slow presentation does not accumulate sleep debt.
void frontend_pace(u64 deadline_ns);

// Frames the SPU should generate before the next field to keep the device queue
// at its target. Returns 0 when no device is open.
u32 frontend_audio_wanted(Frontend* frontend);

// Enables the queue-health summary printed when the frontend closes.
void frontend_audio_stats_enable(Frontend* frontend, bool enabled);

// Latest shell readouts sampled on the presenting thread (500 ms cadence).
struct FrontendPerformanceStats {
  f32 fps = 0.0f;
  f32 frame_ms = 0.0f;
  f32 audio_ms = 0.0f;
};

void frontend_performance_stats(Frontend* frontend,
                                FrontendPerformanceStats* out);

// Supplies the shell drawing callback. It runs once per presented frame, after
// the game picture, in window coordinates, so the interface is never scaled
// with the picture. `draw` may be null.
void frontend_set_ui(Frontend* frontend, void (*draw)(void* ctx), void* ctx);
