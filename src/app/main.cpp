#include "base.h"
#include "bios_scan.h"
#include "bus.h"
#include "frontend_sdl.h"
#include "gpu.h"
#include "launch.h"
#include "log.h"
#include "machine.h"
#include "options.h"
#include "session.h"
#include "settings.h"
#include "ui.h"

// The windowed application is a small state machine over one window:
//
//   Launcher --boot--> Running --pause--> Paused
//      ^                 |  ^              |
//      |                 |  +---resume-----+
//      +--return---------+--reset/replace media--+
//
// The main thread owns the window, the shell, and the Launch; the worker only
// exists while a machine runs. Pause and every media change join the worker
// first, so the threads still share nothing but frames, input, and lifecycle.

enum class MediaKind {
  Bios,
  Disc,
  Executable,
  Card0,
  Card1,
};

static_assert((iz)MediaKind::Bios == 0 && (iz)MediaKind::Disc == 1 &&
              (iz)MediaKind::Executable == 2 && (iz)MediaKind::Card0 == 3 &&
              (iz)MediaKind::Card1 == 4);
static constexpr iz DIALOG_TARGET_COUNT = (iz)MediaKind::Card1 + 1;
static constexpr u32 CONTROLLER_PORT_COUNT = 2;
static constexpr u64 SETTINGS_SAVE_DEBOUNCE_NS = 300'000'000ull;
static constexpr iz APP_ARENA_RESERVE_BYTES = 32 << 20;
static constexpr iz LOG_FILE_LIMIT_BYTES = 1 << 20;

struct App;

struct DialogTarget {
  App* app;
  MediaKind kind;
};

// What a worker needs besides its SessionConfig: the frontend it publishes to.
struct App {
  Arena* arena = nullptr;
  Frontend* frontend = nullptr;
  Ui* ui = nullptr;
  Options options{};
  Options saved_options{}; // what slopstation.ini holds, without argv overrides
  Options options_before{}; // options snapshot before the last UI frame
  int exit_code{};

  Launch launch{};
  LaunchHost launch_host{};
  SpuAudioSink sink{};
  SessionConfig session{};
  HostFrontend host{};

  AppState state{};
  UiMedia media{};
  UiCommand commands{};
  RecentMedia recent{};
  BiosFileList local_bios{};
  Str settings_path{};
  bool settings_dirty{};
  bool settings_failed{};
  u64 settings_saved_ns{};
  DialogTarget dialogs[DIALOG_TARGET_COUNT]{};
  bool dialog_pending{};
  SessionResult result{};
  bool quit{};
  u64 emulation_start{};
  u64 emulation_wall_ns{};
  u64 emulation_fields{};
};

static void app_status(App* app, Str message) {
  app->media.status = str_clone(app->arena, message);
}

static bool path_ends_with_fold(Str path, char const* extension) {
  Str suffix = str_from_cstr(extension);
  if (path.len < suffix.len) {
    return false;
  }
  return str_equal_fold(str_take_tail(path, suffix.len), suffix);
}

static PadState app_pad_input(void* ctx, u32 port) {
  return frontend_pad_state(((App*)ctx)->frontend, port);
}

static void app_pad_output(void* ctx, u32 port, PadOutput output) {
  frontend_pad_output(((App*)ctx)->frontend, port, output);
}

static bool app_should_continue(void* ctx) {
  return frontend_running(((App*)ctx)->frontend);
}

static u64 app_now_ns(void*) { return frontend_now_ns(); }

static void app_pace(void*, u64 deadline_ns) { frontend_pace(deadline_ns); }

static u32 app_audio_wanted(void* ctx) {
  App* app = (App*)ctx;
  // A machine booted without an audio device stays on the cycle clock even if
  // a device is opened later; host-clock advancement is only used when the
  // machine was started on it.
  if (app->launch.machine &&
      app->launch.machine->spu_clock != SpuClock::Host) {
    return 0;
  }
  return frontend_audio_wanted(app->frontend);
}

static void app_after_field(void* ctx) {
  frontend_capture(((App*)ctx)->frontend);
}

static int app_worker(void* data) {
  App* app = (App*)data;
  app->result = session_run(app->session);
  if (!app->result.ok) {
    frontend_fail(app->frontend);
    return 1;
  }
  return 0;
}

static void app_emulation_begin(App* app) {
  app->emulation_start = frontend_now_ns();
}

static void app_emulation_pause(App* app) {
  if (app->emulation_start != 0) {
    app->emulation_wall_ns += frontend_now_ns() - app->emulation_start;
    app->emulation_start = 0;
  }
}

// Stops the worker and pauses the audio device. Used by every transition out
// of a running session.
static void app_stop_session(App* app) {
  frontend_stop_worker(app->frontend);
  if (app->emulation_start != 0) {
    app_emulation_pause(app);
    app->emulation_fields += app->result.fields;
    app->result.fields = 0;
  }
  frontend_audio_pause(app->frontend);
}

static bool app_start_session(App* app) {
  app->result = {};
  app->session = SessionConfig{};
  app->session.machine = app->launch.machine;
  app->session.debug = app->launch.debug;
  app->session.exe_data = app->launch.exe_data;
  app->session.sideload_pending = app->launch.sideload_pending;
  app->session.sideload_pending_out = &app->launch.sideload_pending;
  app->session.precise = app->options.precise;
  app->session.break_at_entry = app->options.break_at_entry;
  app->session.tag_dump_path = app->options.tag_dump;
  app->session.host = app->host;

  frontend_audio_resume(app->frontend);
  if (!frontend_start_worker(app->frontend, app_worker, app)) {
    app_status(app, "could not start the emulation worker");
    return false;
  }
  app_emulation_begin(app);
  app->state = AppState::Running;
  return true;
}

static void app_release_launch(App* app) {
  frontend_set_gpu(app->frontend, nullptr);
  frontend_set_title(app->frontend, Str{});
  frontend_reset_pad_feedback(app->frontend);
  frontend_clear_content(app->frontend);
  if (app->launch.persistent) {
    launch_finish(&app->launch);
  }
}

static bool app_boot_fail(App* app, Str message) {
  app_status(app, message);
  app->state = AppState::Launcher;
  return false;
}

// Starts (or restarts) the selected media from power-on.
static bool app_boot(App* app) {
  if (app->state != AppState::Launcher) {
    app_stop_session(app);
  }
  app_release_launch(app);
  app->media.status = {};

  Options options = app->options;
  options.bios = app->media.bios;
  options.cd = app->media.disc;
  options.exe = app->media.exe;

  if (options.bios.len == 0) {
    return app_boot_fail(app, "no BIOS image selected");
  }
  if (options.cd.len == 0 && options.exe.len == 0) {
    return app_boot_fail(app, "no disc or PS-EXE selected");
  }

  if (!launch_prepare(options, app->launch_host, &app->launch)) {
    Str error = str_clone(app->arena, app->launch.error);
    app_release_launch(app);
    return app_boot_fail(app, error);
  }

  frontend_set_gpu(app->frontend, &app->launch.machine->gpu);
  frontend_set_title(app->frontend, app->launch.title);
  machine_set_spu_clock(
      app->launch.machine,
      frontend_audio_active(app->frontend) ? SpuClock::Host : SpuClock::Cycle);
  app->emulation_wall_ns = 0;
  app->emulation_start = 0;
  app->emulation_fields = 0;

  // Remember what actually booted, newest first.
  Str started = options.exe.len > 0 ? options.exe : options.cd;
  settings_recent_add(app->arena, &app->recent, started);
  app->settings_dirty = true;

  if (!app_start_session(app)) {
    app_release_launch(app);
    app->state = AppState::Launcher;
    return false;
  }
  return true;
}

static void app_pause(App* app) {
  app_stop_session(app);
  app->state = AppState::Paused;
}

static void app_resume(App* app) {
  if (!app->launch.machine) {
    app->state = AppState::Launcher;
    return;
  }
  if (!app_start_session(app)) {
    app->state = AppState::Paused;
  }
}

static void app_reset(App* app) {
  app_stop_session(app);
  frontend_reset_pad_feedback(app->frontend);
  machine_reset(app->launch.machine);
  app->launch.sideload_pending = app->launch.sideload_boot;
  app->emulation_wall_ns = 0;
  app->emulation_fields = 0;
  if (!app_start_session(app)) {
    app->state = AppState::Paused;
  }
}

static void app_return_to_launcher(App* app) {
  app_stop_session(app);
  app_release_launch(app);
  app->state = AppState::Launcher;
}

static void app_set_media(App* app, MediaKind kind, Str path) {
  Str stored = str_clone(app->arena, path);
  switch (kind) {
  case MediaKind::Bios:
    app->media.bios = stored;
    app->saved_options.bios = stored;
    app->settings_dirty = true;
    break;
  case MediaKind::Disc:
    app->media.disc = stored;
    // One medium at a time: an executable left over from an earlier
    // choice would otherwise win the boot over the new disc.
    app->media.exe = {};
    app->saved_options.cd = stored;
    app->saved_options.exe = {};
    app->settings_dirty = true;
    break;
  case MediaKind::Executable:
    app->media.exe = stored;
    app->media.disc = {};
    app->saved_options.exe = stored;
    app->saved_options.cd = {};
    app->settings_dirty = true;
    break;
  case MediaKind::Card0:
    app->options.card0 = stored;
    app->saved_options.card0 = stored;
    app->settings_dirty = true;
    return;
  case MediaKind::Card1:
    app->options.card1 = stored;
    app->saved_options.card1 = stored;
    app->settings_dirty = true;
    return;
  }
  app->media.status = {};

  // A medium chosen while a game runs replaces it, exactly like Open Disc.
  if (app->state != AppState::Launcher) {
    app_boot(app);
  }
}

// Detaches one launcher medium, so a row can go back to "(none)" instead of
// only ever being replaced. Only the launcher rows ask for this, and only
// there is `media` the thing the next boot reads: mid-run it describes the
// launch the worker is running, so a clear there would be silently undone by
// the next boot's options.
static void app_clear_media(App* app, MediaKind kind) {
  if (app->state != AppState::Launcher) {
    return;
  }
  switch (kind) {
  case MediaKind::Bios:
    app->media.bios = {};
    app->saved_options.bios = {};
    break;
  case MediaKind::Disc:
    app->media.disc = {};
    app->saved_options.cd = {};
    break;
  case MediaKind::Executable:
    app->media.exe = {};
    app->saved_options.exe = {};
    break;
  case MediaKind::Card0:
  case MediaKind::Card1:
    return; // no launcher row offers this
  }
  app->media.status = {};
  app->settings_dirty = true;
}

static void app_dialog_file(void* ctx, Str path) {
  DialogTarget* target = (DialogTarget*)ctx;
  target->app->dialog_pending = false;
  if (path.len > 0) {
    app_set_media(target->app, target->kind, path);
  }
}

// A dropped file is routed by kind. A 512 KiB .bin is a BIOS; any other .bin is
// a raw disc image. Anything else is reported and ignored.
static void app_dropped_file(void* ctx, Str path) {
  App* app = (App*)ctx;
  if (app->dialog_pending || path.len == 0) {
    return;
  }
  if (path_ends_with_fold(path, "cue") || path_ends_with_fold(path, "iso")) {
    app_set_media(app, MediaKind::Disc, path);
    return;
  }
  if (path_ends_with_fold(path, "exe")) {
    app_set_media(app, MediaKind::Executable, path);
    return;
  }
  if (path_ends_with_fold(path, "bin")) {
    u64 size = 0;
    bool bios = os_file_size(path, &size) && size == (u64)BUS_BIOS_SIZE;
    app_set_media(app, bios ? MediaKind::Bios : MediaKind::Disc, path);
    return;
  }
  app_status(app,
             str_concat(app->arena, str_from_cstr("unsupported file: "), path));
}

static void app_open_dialog(App* app, MediaKind kind) {
  // One host dialog at a time; a second Select click while one is open is
  // ignored instead of stacking dialogs.
  if (app->dialog_pending) {
    return;
  }
  app->dialog_pending = true;
  switch (kind) {
  case MediaKind::Bios: {
    static FrontendFileFilter const filters[] = {{"BIOS image", "bin"}};
    frontend_open_file_dialog(app->frontend, "Select BIOS", filters, 1,
                              app_dialog_file, &app->dialogs[(iz)kind]);
    break;
  }
  case MediaKind::Disc: {
    static FrontendFileFilter const filters[] = {
        {"Disc images", "cue;iso;bin"},
        {"All files", "*"},
    };
    frontend_open_file_dialog(app->frontend, "Open Disc", filters, 2,
                              app_dialog_file, &app->dialogs[(iz)kind]);
    break;
  }
  case MediaKind::Executable: {
    static FrontendFileFilter const filters[] = {{"PS-EXE", "exe"}};
    frontend_open_file_dialog(app->frontend, "Open Executable", filters, 1,
                              app_dialog_file, &app->dialogs[(iz)kind]);
    break;
  }
  case MediaKind::Card0:
  case MediaKind::Card1: {
    static FrontendFileFilter const filters[] = {
        {"Memory card", "mcd;mcr;bin"},
        {"All files", "*"},
    };
    frontend_open_file_dialog(app->frontend, "Select Memory Card", filters, 2,
                              app_dialog_file, &app->dialogs[(iz)kind]);
    break;
  }
  }
}

// Presentation settings take effect on the running window. Boot-time settings
// are only stored here; the next boot reads them from Options. Window size is
// deliberately absent: it is a one-shot resize command (see
// UiCommand::window_scale_request), never re-applied from a stored setting.
static void app_apply_live_settings(App* app) {
  frontend_set_fullscreen(app->frontend, app->options.fullscreen);
  frontend_set_vsync(app->frontend, app->options.vsync);
  // Store the desired gain before opening a device so a runtime unmute never
  // starts at the wrong volume.
  frontend_set_volume(app->frontend,
                      app->options.no_audio ? 0 : app->options.volume);
  frontend_set_audio_enabled(app->frontend, !app->options.no_audio);
  frontend_set_rumble_enabled(app->frontend, app->options.rumble_enabled);
}

// Mirrors the current gamepad-to-port assignment into Options so the next
// save stores the identities of the controllers on ports 1 and 2.
static u32 app_gamepad_list(App* app, FrontendGamepadInfo* infos) {
  return frontend_gamepad_list(app->frontend, infos, FRONTEND_GAMEPAD_LIMIT);
}

static void app_sync_controller_options(App* app) {
  FrontendGamepadInfo infos[FRONTEND_GAMEPAD_LIMIT];
  u32 count = app_gamepad_list(app, infos);
  for (u32 port = 0; port < CONTROLLER_PORT_COUNT; port++) {
    Str identity{};
    for (u32 i = 0; i < count; i++) {
      if (infos[i].port == (s32)port) {
        identity = str_clone(app->arena, infos[i].identity);
        break;
      }
    }
    app->options.controller[port] = identity;
    app->saved_options.controller[port] = identity;
  }
  app->settings_dirty = true;
}

static void app_assign_controller(App* app, s32 port, u32 device, bool detach) {
  if (port < 0 || port >= (s32)CONTROLLER_PORT_COUNT) {
    return;
  }
  if (detach) {
    FrontendGamepadInfo infos[FRONTEND_GAMEPAD_LIMIT];
    u32 count = app_gamepad_list(app, infos);
    for (u32 i = 0; i < count; i++) {
      if (infos[i].port == port) {
        (void)frontend_assign_gamepad(app->frontend, infos[i].device, -1);
        break;
      }
    }
  } else {
    (void)frontend_assign_gamepad(app->frontend, device, port);
  }
  app_sync_controller_options(app);
}

static void app_fill_controllers(App* app, UiControllers* out) {
  *out = {};
  FrontendGamepadInfo infos[FRONTEND_GAMEPAD_LIMIT];
  u32 count = app_gamepad_list(app, infos);
  u32 listed = count < UI_CONTROLLER_LIMIT ? count : UI_CONTROLLER_LIMIT;
  out->device_count = listed;
  for (u32 i = 0; i < listed; i++) {
    out->devices[i] = {infos[i].device, infos[i].name, infos[i].port};
  }
  for (u32 port = 0; port < CONTROLLER_PORT_COUNT; port++) {
    UiControllerPort& view = out->ports[port];
    for (u32 i = 0; i < count; i++) {
      if (infos[i].port == (s32)port) {
        view.has_device = true;
        view.name = infos[i].name;
        break;
      }
    }
    FrontendPadStatus status{};
    (void)frontend_pad_status(app->frontend, port, &status);
    view.analog = status.analog;
    view.mode_locked = status.mode_locked;
  }
}

// Copies the settings the menus changed into the snapshot that slopstation.ini
// stores, so a one-off command-line flag is not written back as the new
// default. `before` is the option snapshot taken before the UI frame.
static void app_sync_saved_options(App* app, Options const* before) {
  Options& to = app->saved_options;
  Options const& from = app->options;
  if (from.fullscreen != before->fullscreen) {
    to.fullscreen = from.fullscreen;
  }
  if (from.vsync != before->vsync) {
    to.vsync = from.vsync;
  }
  if (from.no_audio != before->no_audio) {
    to.no_audio = from.no_audio;
  }
  if (from.volume != before->volume) {
    to.volume = from.volume;
  }
  if (from.region != before->region || from.region_set != before->region_set) {
    to.region = from.region;
    to.region_set = from.region_set;
  }
  if (from.jit != before->jit) {
    to.jit = from.jit;
  }
  if (from.fastmem != before->fastmem) {
    to.fastmem = from.fastmem;
  }
  if (from.fast_boot != before->fast_boot) {
    to.fast_boot = from.fast_boot;
  }
  if (from.no_cache != before->no_cache) {
    to.no_cache = from.no_cache;
  }
  if (from.rumble_enabled != before->rumble_enabled) {
    to.rumble_enabled = from.rumble_enabled;
  }
}

// Copies the frontend's remembered windowed placement into Options. Returns
// true when it changed, so the caller can sync the saved snapshot and let the
// coalesced save persist it. Fullscreen and maximized sizes never reach here:
// the frontend cache only ever holds windowed geometry.
static bool app_sync_window_geometry(App* app) {
  FrontendWindowPlacement placement{};
  frontend_window_geometry(app->frontend, &placement);
  if (!placement.has_geometry) {
    return false;
  }
  Options& options = app->options;
  if (options.window_geometry_set && options.window_x == placement.x &&
      options.window_y == placement.y &&
      options.window_width == placement.width &&
      options.window_height == placement.height) {
    return false;
  }
  options.window_x = placement.x;
  options.window_y = placement.y;
  options.window_width = placement.width;
  options.window_height = placement.height;
  options.window_geometry_set = true;
  return true;
}

static void app_persist_window_geometry(App* app) {
  // Only user-driven move/resize is a setting; --scale and menu size requests
  // are one-shot commands and must not overwrite saved geometry.
  if (!frontend_consume_user_geometry_changed(app->frontend)) {
    return;
  }
  if (!app_sync_window_geometry(app)) {
    return;
  }
  app->saved_options.window_x = app->options.window_x;
  app->saved_options.window_y = app->options.window_y;
  app->saved_options.window_width = app->options.window_width;
  app->saved_options.window_height = app->options.window_height;
  app->saved_options.window_geometry_set = app->options.window_geometry_set;
  app->settings_dirty = true;
}

static bool app_command_present(UiCommand const& command) {
  return command.quit || command.boot || command.pause || command.resume ||
         command.reset || command.return_to_launcher || command.open_bios ||
         command.open_disc || command.open_exe || command.remove_bios ||
         command.remove_disc || command.remove_exe || command.open_card0 ||
         command.open_card1 || command.open_recent >= 0 ||
         command.choose_local_bios >= 0 || command.settings_changed ||
         command.window_scale_request >= 0 || command.controller_assign ||
         command.controller_analog_request;
}

static void app_save_settings(App* app) {
  Str error;
  if (!settings_save(app->arena, app->settings_path, app->saved_options,
                     app->recent, &error)) {
    // Keep dirty so a later attempt (including shutdown) can still succeed;
    // pace retries with the debounce timestamp to avoid status spam.
    app->settings_saved_ns = frontend_now_ns();
    if (!app->settings_failed) {
      app->settings_failed = true;
      app_status(app, error);
    }
    return;
  }
  app->settings_dirty = false;
  app->settings_failed = false;
  app->settings_saved_ns = frontend_now_ns();
}

static void app_apply_commands(App* app) {
  UiCommand command = app->commands;
  app->commands = {};
  bool any_command = app_command_present(command);

  if (command.open_bios) {
    app_open_dialog(app, MediaKind::Bios);
  }
  if (command.open_disc) {
    app_open_dialog(app, MediaKind::Disc);
  }
  if (command.open_exe) {
    app_open_dialog(app, MediaKind::Executable);
  }
  if (command.remove_bios) {
    app_clear_media(app, MediaKind::Bios);
  }
  if (command.remove_disc) {
    app_clear_media(app, MediaKind::Disc);
  }
  if (command.remove_exe) {
    app_clear_media(app, MediaKind::Executable);
  }
  if (command.open_card0) {
    app_open_dialog(app, MediaKind::Card0);
  }
  if (command.open_card1) {
    app_open_dialog(app, MediaKind::Card1);
  }
  if (command.open_recent >= 0 &&
      (u32)command.open_recent < app->recent.count) {
    Str path = app->recent.paths[command.open_recent];
    app_set_media(app,
                  path_ends_with_fold(path, "exe") ? MediaKind::Executable
                                                   : MediaKind::Disc,
                  path);
  }
  if (command.choose_local_bios >= 0 &&
      (u32)command.choose_local_bios < app->local_bios.count) {
    app_set_media(app, MediaKind::Bios,
                  app->local_bios.entries[command.choose_local_bios].path);
  }
  if (command.controller_assign) {
    app_assign_controller(app, command.controller_assign_port,
                          command.controller_assign_device,
                          command.controller_assign_detach);
  }
  if (command.controller_analog_request &&
      command.controller_analog_port >= 0 &&
      command.controller_analog_port < (s32)CONTROLLER_PORT_COUNT) {
    frontend_pad_request_analog(app->frontend,
                                (u32)command.controller_analog_port);
  }
  if (command.settings_changed) {
    app_apply_live_settings(app);
    app_sync_saved_options(app, &app->options_before);
    app->settings_dirty = true;
  }
  if (command.window_scale_request >= 0) {
    frontend_set_scale(app->frontend, (u32)command.window_scale_request);
  }
  if (command.pause && app->state == AppState::Running) {
    app_pause(app);
  }
  if (command.resume && app->state == AppState::Paused) {
    app_resume(app);
  }
  if (command.reset && app->launch.machine) {
    app_reset(app);
  }
  if (command.return_to_launcher && app->state != AppState::Launcher) {
    app_return_to_launcher(app);
  }
  if (command.boot && app->state == AppState::Launcher) {
    app_boot(app);
  }
  if (command.quit) {
    app->quit = true;
  }
  if (any_command) {
    // Command effects (pause, settings, media) are not SDL events, so the
    // next iteration must present even if no event arrives.
    frontend_invalidate(app->frontend);
  }
}

// Runs on the main thread between ImGui::NewFrame and ImGui::Render.
static void window_draw_ui(void* ctx) {
  App* app = (App*)ctx;
  UiControllers controllers{};
  app_fill_controllers(app, &controllers);
  FrontendPerformanceStats performance{};
  frontend_performance_stats(app->frontend, &performance);
  FrontendScaleRange scale_range = frontend_scale_range(app->frontend);
  UiModel model{
      .state = app->state,
      .media = app->media,
      .options = &app->options,
      .recent = &app->recent,
      .local_bios = &app->local_bios,
      .controllers = &controllers,
      .settings_locked = app->state != AppState::Launcher,
      .stats = {performance.fps, performance.frame_ms, performance.audio_ms},
      .window_scale_current = scale_range.current,
      .window_scale_limit = scale_range.limit,
  };
  app->options_before = app->options;
  ui_frame(app->ui, model, &app->commands);
}

int main(int argc, char** argv) {
  // The version is answered before the arena and the settings file exist, so
  // asking a packaged binary what it is leaves the directory untouched.
  if (options_version_requested(argc, argv)) {
    options_print_version(FrontendKind::App);
    return 0;
  }

  Arena* arena = arena_create(APP_ARENA_RESERVE_BYTES);
  DEFER({ arena_destroy(arena); });

  // Diagnostics go to the console and, so a double-click launch leaves a
  // record, to slopstation.log beside the binary. The file is capped at 1 MiB.
  slop::log::init(slop::log::Level::Info);
  DEFER({ slop::log::shutdown(); });
  Str log_directory;
  if (os_executable_dir(arena, &log_directory)) {
    Str log_path =
        str_join(arena, log_directory, str_from_cstr("slopstation.log"));
    (void)slop::log::add_file_sink(log_path, LOG_FILE_LIMIT_BYTES);
  }
  LOG_INFO(Shell, "slopstation started");

  // Settings are the base layer: defaults, then slopstation.ini, then argv. The
  // parser only writes the options it sees, so explicit flags win.
  Options options{};
  Str warnings;
  Str settings_path = settings_default_path(arena);
  RecentMedia recent{};
  settings_load(arena, settings_path, &options, &recent, &warnings);
  Options saved_options = options;

  // Only the command line may start a game. Paths remembered in slopstation.ini
  // fill the launcher, but they never boot on their own.
  bool args_disc = false;
  bool args_exe = false;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--cd") == 0) {
      args_disc = true;
    } else if (std::strcmp(argv[i], "--exe") == 0) {
      args_exe = true;
    }
  }

  int parsed = options_parse(argc, argv, FrontendKind::App, &options);
  if (parsed > 0) {
    return 0;
  }
  if (parsed < 0) {
    return 1;
  }

  App app{
      .arena = arena,
      .options = options,
      .saved_options = saved_options,
      .launch_host =
          {
              .pad_input = app_pad_input,
              .pad_output = app_pad_output,
          },
      .host =
          {
              .should_continue = app_should_continue,
              .stop_on_frame = true,
              .now_ns = app_now_ns,
              .pace = app_pace,
              .audio_wanted = app_audio_wanted,
              .after_field = app_after_field,
          },
      .state = AppState::Launcher,
      .media =
          {
              .bios = str_clone(arena, options.bios),
              .disc = str_clone(arena, options.cd),
              .exe = str_clone(arena, options.exe),
              .status = warnings,
          },
      .recent = recent,
      .settings_path = settings_path,
      .dialogs =
          {
              {&app, MediaKind::Bios},
              {&app, MediaKind::Disc},
              {&app, MediaKind::Executable},
              {&app, MediaKind::Card0},
              {&app, MediaKind::Card1},
          },
  };

  // The callbacks point back at the app, so wire them after it exists.
  app.launch_host.pad_input_ctx = &app;
  app.launch_host.pad_output_ctx = &app;
  app.launch_host.audio_sink = &app.sink;
  app.host.ctx = &app;

  // A command-line medium is exclusive: `--cd` drops a remembered executable
  // and `--exe` drops a remembered disc, so one boot source is chosen.
  if (args_disc && !args_exe) {
    app.media.exe = {};
  } else if (args_exe && !args_disc) {
    app.media.disc = {};
  }

  FrontendWindowPlacement saved_placement{
      .has_geometry = options.window_geometry_set,
      .x = options.window_x,
      .y = options.window_y,
      .width = options.window_width,
      .height = options.window_height,
  };
  FrontendControllerConfig controller_config{
      .saved_identity = {options.controller[0], options.controller[1]},
      .rumble_enabled = options.rumble_enabled,
  };
  app.frontend = frontend_create(arena, options.scale, options.scale_set,
                                 &saved_placement, Str{}, &app.sink,
                                 controller_config);
  if (!app.frontend) {
    return 1;
  }

  app.ui = ui_create(arena);
  bios_find_beside_executable(arena, &app.local_bios);
  frontend_set_ui(app.frontend, window_draw_ui, &app);
  frontend_set_drop_handler(app.frontend, app_dropped_file, &app);
  frontend_audio_stats_enable(app.frontend, options.audio_stats);
  app_apply_live_settings(&app);

  // Only an argument boot; a remembered path waits in the launcher.
  if (args_disc || args_exe) {
    app_boot(&app);
  }

  // The main thread only pumps events, presents, and services the shell; the
  // worker emulates and fills the audio queue while the window is dragged.
  while (!app.quit) {
    if (!frontend_wait(app.frontend)) {
      break;
    }
    if (frontend_failed(app.frontend)) {
      app_status(&app, "the emulation session failed");
      app.exit_code = 1;
      break;
    }
    frontend_present(app.frontend);
    app_apply_commands(&app);

    app_persist_window_geometry(&app);

    // Coalesce slider drags into one write every few hundred milliseconds.
    if (app.settings_dirty &&
        frontend_now_ns() - app.settings_saved_ns > SETTINGS_SAVE_DEBOUNCE_NS) {
      app_save_settings(&app);
    }
  }

  app_stop_session(&app);

  // The machine gates these numbers, so report before the launch is released.
  if (app.options.audio_stats && app.launch.machine) {
    Machine* machine = app.launch.machine;
    f64 wall = (f64)app.emulation_wall_ns / 1'000'000'000.0;
    f64 emulated = (f64)machine->cpu.cycles_total / (f64)GPU_CPU_CLOCK_HZ;
    f64 field_ms = (f64)gpu_field_duration_ns(&machine->gpu) / 1'000'000.0;
    bool pal = machine->gpu.status_pal != 0;
    LOG_INFO(
        Host,
        "emulation: wall={:.2f}s emulated={:.2f}s cpu_rate={:.2f}x clock={} "
        "video={} field_ms={:.2f} frames={} fps={:.1f}",
        wall, emulated, wall > 0.0 ? emulated / wall : 0.0,
        machine->spu_clock == SpuClock::Host ? "host" : "cycle",
        pal ? "PAL" : "NTSC", field_ms, app.emulation_fields,
        wall > 0.0 ? (f64)app.emulation_fields / wall : 0.0);
  }

  app_release_launch(&app);
  app_persist_window_geometry(&app);
  if (app.settings_dirty) {
    app_save_settings(&app);
  }

  frontend_destroy(app.frontend);
  return app.exit_code;
}
