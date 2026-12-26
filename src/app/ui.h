#pragma once

#include "base.h"
#include "bios_scan.h"
#include "options.h"
#include "settings.h"

// Shell state, owned by main.cpp and shown by the UI.
enum class AppState {
  Launcher,
  Running,
  Paused,
};

// The media the next boot will use. All views are arena-owned and may be empty.
struct UiMedia {
  Str bios;
  Str disc;
  Str exe;
  Str status; // last failure or warning, empty when there is nothing to say
};

// Connected gamepads and the live state of the two controller ports. Views are
// owned by the frontend for the duration of the UI frame.
inline constexpr u32 UI_CONTROLLER_LIMIT = 8;
// Derived from Options::controller so the shell, frontend slots, and saved
// controller paths share one port count.
inline constexpr u32 APP_CONTROLLER_PORT_COUNT =
    (u32)countof(((Options const*)nullptr)->controller);

struct UiControllerDevice {
  u32 device;
  Str name;
  s32 port; // -1 unassigned, otherwise 0/1
};

struct UiControllerPort {
  bool has_device;
  Str name;
  bool analog;
  bool mode_locked;
};

struct UiControllers {
  UiControllerDevice devices[UI_CONTROLLER_LIMIT];
  u32 device_count;
  UiControllerPort ports[APP_CONTROLLER_PORT_COUNT];
};

// Live performance readouts shown in the bottom status bar.
struct UiStats {
  f32 fps;
  f32 frame_ms;
  f32 audio_ms;
};

// Everything the shell reads and edits. `options` and `recent` are mutated in
// place; main.cpp saves and applies the result when `settings_changed` is set.
struct UiModel {
  AppState state;
  UiMedia media;
  Options* options;
  RecentMedia* recent;
  BiosFileList const* local_bios;
  UiControllers const* controllers;
  bool settings_locked; // a machine is running: boot-time settings wait
  UiStats stats;
  u32 window_scale_current; // whole multiple currently shown
  u32 window_scale_limit;   // largest multiple that fits the display
};

// What the shell asked for this frame. main.cpp clears the struct and then
// performs every set command.
struct UiCommand {
  bool quit = false;
  bool boot = false;
  bool pause = false;
  bool resume = false;
  bool reset = false;
  bool return_to_launcher = false;
  bool open_bios = false;
  bool open_disc = false;
  bool open_exe = false;
  bool remove_bios = false;
  bool remove_disc = false;
  bool remove_exe = false;
  bool open_card0 = false;
  bool open_card1 = false;
  s32 open_recent = -1;
  s32 choose_local_bios = -1;
  bool settings_changed = false;
  s32 window_scale_request =
      -1; // one-shot resize: 0 = fit desktop, 1..8 = whole multiples
  bool controller_assign = false;
  s32 controller_assign_port = 0;
  u32 controller_assign_device = 0;
  bool controller_assign_detach = false;
  bool controller_analog_request = false;
  s32 controller_analog_port = 0;
};

struct Ui;

Ui* ui_create(Arena* arena);

// Applies the shell's dark-grey theme and rounding. Call once after the ImGui
// context exists and before the first frame.
void ui_apply_style();

// Loads the interface and icon fonts and scales the style for the monitor.
// Call once after ui_apply_style(). `arena` only needs to outlive the call.
void ui_load_fonts(Arena* arena, f32 scale);

// Draws one frame: the menu bar in every state and the launcher when no game
// is running. Called between ImGui::NewFrame and ImGui::Render.
void ui_frame(Ui* ui, UiModel const& model, UiCommand* command);
