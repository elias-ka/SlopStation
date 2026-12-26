#include "frontend_sdl.h"
#include "log.h"
#include "options.h"
#include "str_format.h"
#include "ui.h"

#include "gpu.h"
#include "pad.h"

#include <SDL3/SDL.h>

#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <cmath>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <portable-file-dialogs.h>
// windows.h (via rpcndr.h) defines `small` as `char`, which would rewrite
// PadOutput::small in this translation unit.
#undef small

struct PadSnapshotSlot {
  SDL_AtomicInt seq;
  PadState state;
};

struct PadFeedbackSlot {
  SDL_AtomicInt seq;
  PadOutput output;
};

struct GamepadDevice {
  SDL_Gamepad* handle;
  SDL_JoystickID id;
  Str name;
  Str identity;
  s32 port; // -1 unassigned, otherwise the SIO0 port
  bool rumbling;
  PadOutput last_rumble;
  u64 rumble_refresh_ns;
};

static constexpr u32 FRONTEND_RUMBLE_REFRESH_MS = 250;
static constexpr u64 FRONTEND_RUMBLE_REFRESH_NS = 100'000'000ull;
static constexpr u32 FRONTEND_PORT_COUNT = 2;
static constexpr u32 FRONTEND_BASE_WIDTH = 320;
static constexpr u32 FRONTEND_BASE_HEIGHT = 240;
static constexpr u32 FRONTEND_AUDIO_TRIM_CHUNK_BYTES = 8192;
static constexpr u32 CONTROLLER_GUID_HEX_LEN = 32;
static constexpr u32 CONTROLLER_SERIAL_MAX_BYTES = 64;
static constexpr u32 CONTROLLER_SERIAL_HEX_LEN =
    CONTROLLER_SERIAL_MAX_BYTES * 2;
static constexpr f32 UI_SCALE_REFERENCE_HEIGHT = 900.0f;
static constexpr f32 UI_SCALE_MIN = 1.0f;
static constexpr f32 UI_SCALE_MAX = 3.0f;
static constexpr u64 FRONTEND_STATS_INTERVAL_NS = 500'000'000ull;
static constexpr Sint16 TRIGGER_PRESS_THRESHOLD = 16384;
static constexpr f32 STICK_DIGITAL_THRESHOLD = 0.5f;
static constexpr u32 RUMBLE_LARGE_TO_U16_SCALE = 257u;
static constexpr Uint16 RUMBLE_HIGH_STRENGTH = 0xFFFFu;

// A mapped keyboard tap can begin and end between two published snapshots
// while the main thread is blocked presenting. Keep the press in the snapshot
// for three NTSC fields from the key-down edge so an at-field-rate controller
// poll cannot miss it, while still expiring if the guest stops polling.
static constexpr u64 FRONTEND_KEY_LATCH_NS = 50'000'000ull;

struct KeyboardButtonMap {
  SDL_Scancode scancode;
  u16 pad_button;
};

static constexpr KeyboardButtonMap KEYBOARD_BUTTON_MAP[] = {
    {SDL_SCANCODE_UP, PAD_BUTTON_UP},
    {SDL_SCANCODE_DOWN, PAD_BUTTON_DOWN},
    {SDL_SCANCODE_LEFT, PAD_BUTTON_LEFT},
    {SDL_SCANCODE_RIGHT, PAD_BUTTON_RIGHT},
    {SDL_SCANCODE_X, PAD_BUTTON_CROSS},
    {SDL_SCANCODE_Z, PAD_BUTTON_SQUARE},
    {SDL_SCANCODE_C, PAD_BUTTON_CIRCLE},
    {SDL_SCANCODE_V, PAD_BUTTON_TRIANGLE},
    {SDL_SCANCODE_RETURN, PAD_BUTTON_START},
    {SDL_SCANCODE_BACKSPACE, PAD_BUTTON_SELECT},
    {SDL_SCANCODE_Q, PAD_BUTTON_L1},
    {SDL_SCANCODE_E, PAD_BUTTON_R1},
    {SDL_SCANCODE_1, PAD_BUTTON_L2},
    {SDL_SCANCODE_3, PAD_BUTTON_R2},
};

static constexpr u32 KEYBOARD_BUTTON_COUNT = (u32)countof(KEYBOARD_BUTTON_MAP);

struct Frontend {
  SDL_Window* window;
  SDL_Renderer* renderer;
  SDL_Texture* texture;
  SDL_AudioStream* audio;
  SpuAudioSink* sink;
  Gpu const* gpu;
  Arena* arena; // owns the title and the frame buffer
  bool has_content;
  // Main thread only: a drained event or explicit invalidation means the
  // next present has something new to draw even without a published frame.
  bool present_dirty;
  u32 output_width;
  u32 output_height;
  // Dimensions of the frame currently uploaded to `texture`. Main thread only;
  // the worker may publish a differently sized frame while it is read.
  u32 texture_width;
  u32 texture_height;
  // last windowed geometry; never a fullscreen size
  FrontendWindowPlacement window_placement;
  bool user_geometry_changed;

  // Published frame. `frame` and its dimensions are guarded by `frame_mutex`;
  // `has_frame` says whether the newest publication is still unpresented. The
  // worker converts directly into `frame` under the mutex, so no second
  // conversion buffer is needed and the copy is just the texture upload.
  SDL_Mutex* frame_mutex;
  SDL_Mutex* audio_mutex;
  u32* frame;
  u32 frame_width;
  u32 frame_height;
  SDL_AtomicInt has_frame;
  SDL_AtomicInt frame_event_pending;

  // Controller state sampled on the main thread and read by the worker, plus
  // pad mode/rumble feedback published by the worker.
  PadSnapshotSlot snapshots[FRONTEND_PORT_COUNT];
  PadFeedbackSlot feedback[FRONTEND_PORT_COUNT];
  u32 analog_generation[FRONTEND_PORT_COUNT];
  bool rumble_enabled;
  // Ticks deadline per mapped key after a KEY_DOWN edge; zero means no
  // pending latch. Main thread only.
  u64 keyboard_latch_until[KEYBOARD_BUTTON_COUNT];

  // SDL gamepads owned by the main thread. Device views are arena strings.
  bool gamepads_ready;
  GamepadDevice devices[FRONTEND_GAMEPAD_LIMIT];
  u32 device_count;
  Str saved_identity[FRONTEND_PORT_COUNT];

  // Shell overlay. `ui_draw` runs on the main thread once per presented
  // frame, after the game picture, in window coordinates.
  bool imgui;
  void (*ui_draw)(void* ctx);
  void* ui_ctx;
  void (*on_drop)(void* ctx, Str path);
  void* drop_ctx;

  // One host file dialog at a time. Portable File Dialogs runs the dialog on
  // its own thread; the main thread polls completion in frontend_wait.
  pfd::open_file* dialog;
  void (*dialog_on_file)(void*, Str path);
  void* dialog_ctx;

  // Worker lifecycle.
  SDL_Thread* worker;
  SDL_AtomicInt running;
  SDL_AtomicInt failed;

  // Shell frame meter. The emulation thread counts published frames; the
  // presenting thread turns the count into a rate for the status bar.
  SDL_AtomicInt stats_frames;
  u64 stats_last_ns;
  u32 stats_last_frames;
  f32 stats_fps;
  f32 stats_frame_ms;
  f32 stats_audio_ms;

  // Queue health for `--audio-stats`. Zero-filled until the device opens.
  u32 audio_min_queued;
  u32 audio_max_queued;
  u64 audio_frames;
  u32 audio_empty_pushes;
  u32 audio_trims;
  u32 audio_trimmed_frames;
  u64 audio_requests;
  u64 audio_requested_frames;
  char const* audio_driver;
  int audio_device_rate;
  int audio_dst_frame_bytes;
  int audio_dst_rate;
  bool audio_primed;
  bool audio_stats;
  u32 volume;
};

static void frontend_publish_inputs(Frontend* frontend);
static void frontend_apply_rumble(Frontend* frontend);

static void frontend_clear_key_latches(Frontend* frontend) {
  mem_zero(frontend->keyboard_latch_until,
           (iz)sizeof(frontend->keyboard_latch_until));
}

static void frontend_note_key_down(Frontend* frontend, SDL_Scancode scancode,
                                   bool repeat) {
  if (repeat) {
    return;
  }
  // While the shell wants the keyboard, keys drive the menu instead; do not
  // retain them for the game once the menu closes.
  if (frontend->imgui && ImGui::GetIO().WantCaptureKeyboard) {
    return;
  }
  for (u32 i = 0; i < KEYBOARD_BUTTON_COUNT; i++) {
    if (KEYBOARD_BUTTON_MAP[i].scancode == scancode) {
      frontend->keyboard_latch_until[i] =
          (u64)SDL_GetTicksNS() + FRONTEND_KEY_LATCH_NS;
      return;
    }
  }
}

// SDL converts from the SPU's 44.1 kHz to whatever the device runs at, so the
// core never needs a resampler.
static constexpr u32 FRONTEND_AUDIO_RATE = 44100;
static constexpr u32 FRONTEND_AUDIO_CHANNELS = 2;

// Three NTSC fields (~50 ms) of cushion. The producer is the emulation thread,
// so the target has to cover one slow field; a two-field target underruns when
// a field takes longer than 33 ms. The maximum bounds latency and trim work.
static constexpr u32 FRONTEND_AUDIO_TARGET_FRAMES = 2205;
static constexpr u32 FRONTEND_AUDIO_MAX_FRAMES = 4410;
static constexpr u32 FRONTEND_AUDIO_FRAME_BYTES =
    FRONTEND_AUDIO_CHANNELS * (u32)sizeof(s16);

static u32 frontend_audio_queued_unlocked(Frontend* frontend) {
  if (!frontend || !frontend->audio) {
    return 0;
  }
  int bytes = SDL_GetAudioStreamQueued(frontend->audio);
  return bytes > 0 ? (u32)bytes / FRONTEND_AUDIO_FRAME_BYTES : 0;
}

static u32 frontend_audio_queued(Frontend* frontend) {
  if (!frontend || !frontend->audio_mutex) {
    return 0;
  }
  SDL_LockMutex(frontend->audio_mutex);
  u32 const queued = frontend_audio_queued_unlocked(frontend);
  SDL_UnlockMutex(frontend->audio_mutex);
  return queued;
}

static u32 frontend_audio_queued_query(void* ctx) {
  return frontend_audio_queued((Frontend*)ctx);
}

// Discards the oldest queued audio instead of resetting the stream. A whole
// stream reset produces a discontinuity in every queued sample at once; a
// single short gap at the queue head is far less audible.
//
// SDL_GetAudioStreamQueued reports source-format bytes, while
// SDL_GetAudioStreamData returns converted/resampled destination bytes. Derive
// both the request size and the source frames consumed from the device spec so
// trimming works at any device rate, format, or channel count.
static u32 frontend_audio_trim(Frontend* frontend, u32 queued_frames) {
  if (queued_frames <= FRONTEND_AUDIO_TARGET_FRAMES) {
    return 0;
  }
  u32 discard = queued_frames - FRONTEND_AUDIO_TARGET_FRAMES;
  u32 discarded = 0;
  int const dst_frame_bytes = frontend->audio_dst_frame_bytes;
  int const dst_rate = frontend->audio_dst_rate;
  DCHECK(dst_frame_bytes > 0 && dst_rate > 0);
  u32 const max_dst_frames =
      FRONTEND_AUDIO_TRIM_CHUNK_BYTES / (u32)dst_frame_bytes;
  alignas(16) u8 scratch[FRONTEND_AUDIO_TRIM_CHUNK_BYTES];
  while (discarded < discard) {
    u32 remaining = discard - discarded;
    u64 wanted_dst_frames =
        ((u64)remaining * (u64)dst_rate + FRONTEND_AUDIO_RATE - 1) /
        FRONTEND_AUDIO_RATE;
    if (wanted_dst_frames > max_dst_frames) {
      wanted_dst_frames = max_dst_frames;
    }
    int got = SDL_GetAudioStreamData(
        frontend->audio, scratch,
        (int)(wanted_dst_frames * (u64)dst_frame_bytes));
    if (got <= 0) {
      return discarded;
    }
    u32 got_dst_frames = (u32)got / (u32)dst_frame_bytes;
    if (got_dst_frames == 0) {
      return discarded;
    }
    u64 src_frames =
        ((u64)got_dst_frames * FRONTEND_AUDIO_RATE + (u64)dst_rate - 1) /
        (u64)dst_rate;
    u32 consumed = src_frames > remaining ? remaining : (u32)src_frames;
    discarded += consumed;
    frontend->audio_trimmed_frames += consumed;
    frontend->audio_trims++;
  }
  return discarded;
}

static void frontend_audio_push(void* ctx, s16 const* frames, u32 frame_count) {
  Frontend* frontend = (Frontend*)ctx;
  if (!frontend || !frontend->audio_mutex) {
    return;
  }
  SDL_LockMutex(frontend->audio_mutex);
  if (!frontend->audio) {
    SDL_UnlockMutex(frontend->audio_mutex);
    return;
  }

  u32 queued = frontend_audio_queued_unlocked(frontend);
  if (queued > 0) {
    frontend->audio_primed = true;
  }
  if (frontend->audio_primed) {
    if (queued < frontend->audio_min_queued) {
      frontend->audio_min_queued = queued;
    }
    if (queued == 0) {
      frontend->audio_empty_pushes++;
    }
  }
  if (queued > FRONTEND_AUDIO_MAX_FRAMES) {
    queued -= frontend_audio_trim(frontend, queued);
  }

  if (!SDL_PutAudioStreamData(frontend->audio, frames,
                              (int)(frame_count * FRONTEND_AUDIO_FRAME_BYTES))) {
    LOG_WARNING(Shell, "SDL_PutAudioStreamData failed: {}", SDL_GetError());
    SDL_UnlockMutex(frontend->audio_mutex);
    return;
  }
  frontend->audio_frames += frame_count;

  // The stream only changed by the frames just pushed (and any trimmed above),
  // so the new depth is known without a second SDL queue query.
  queued += frame_count;
  if (queued > frontend->audio_max_queued) {
    frontend->audio_max_queued = queued;
  }
  SDL_UnlockMutex(frontend->audio_mutex);
}

// Frames to generate before the next field: enough to return the queue to the
// target, or zero when it is already there. Also enforces the latency ceiling.
u32 frontend_audio_wanted(Frontend* frontend) {
  if (!frontend || !frontend->audio_mutex) {
    return 0;
  }
  SDL_LockMutex(frontend->audio_mutex);
  if (!frontend->audio) {
    SDL_UnlockMutex(frontend->audio_mutex);
    return 0;
  }
  u32 queued = frontend_audio_queued_unlocked(frontend);
  if (queued > FRONTEND_AUDIO_MAX_FRAMES) {
    queued -= frontend_audio_trim(frontend, queued);
  }
  frontend->audio_requests++;
  u32 want = 0;
  if (queued < FRONTEND_AUDIO_TARGET_FRAMES) {
    want = FRONTEND_AUDIO_TARGET_FRAMES - queued;
    frontend->audio_requested_frames += want;
  }
  SDL_UnlockMutex(frontend->audio_mutex);
  return want;
}

void frontend_audio_stats_enable(Frontend* frontend, bool enabled) {
  if (frontend) {
    frontend->audio_stats = enabled;
  }
}

void frontend_performance_stats(Frontend* frontend,
                                FrontendPerformanceStats* out) {
  if (!out) {
    return;
  }
  *out = {};
  if (frontend) {
    out->fps = frontend->stats_fps;
    out->frame_ms = frontend->stats_frame_ms;
    out->audio_ms = frontend->stats_audio_ms;
  }
}

void frontend_set_ui(Frontend* frontend, void (*draw)(void* ctx), void* ctx) {
  if (!frontend) {
    return;
  }
  frontend->ui_draw = draw;
  frontend->ui_ctx = ctx;
}

void frontend_set_drop_handler(Frontend* frontend,
                               void (*on_drop)(void*, Str path), void* ctx) {
  if (!frontend) {
    return;
  }
  frontend->on_drop = on_drop;
  frontend->drop_ctx = ctx;
}

// While a session is paused the device stops consuming, so the queued cushion
// survives the pause instead of draining into an underrun.
void frontend_audio_pause(Frontend* frontend) {
  if (frontend && frontend->audio_mutex) {
    SDL_LockMutex(frontend->audio_mutex);
    if (frontend->audio) {
      SDL_PauseAudioStreamDevice(frontend->audio);
    }
    SDL_UnlockMutex(frontend->audio_mutex);
  }
}

void frontend_audio_resume(Frontend* frontend) {
  if (frontend && frontend->audio_mutex) {
    SDL_LockMutex(frontend->audio_mutex);
    if (frontend->audio) {
      (void)SDL_ResumeAudioStreamDevice(frontend->audio);
    }
    SDL_UnlockMutex(frontend->audio_mutex);
  }
}

void frontend_clear_content(Frontend* frontend) {
  if (frontend) {
    frontend->has_content = false;
    frontend->present_dirty = true;
    frontend->stats_last_ns = 0;
    frontend->stats_last_frames = 0;
    frontend->stats_fps = 0.0f;
    frontend->stats_frame_ms = 0.0f;
    frontend->stats_audio_ms = 0.0f;
  }
}

// The largest whole multiple of the base image that fits the primary
// display's usable bounds, at least 1. A requested scale of 0 (fit) or one
// that would not fit is reduced to it.
static u32 frontend_fit_scale(u32 base_width, u32 base_height, u32 requested) {
  if (base_width == 0 || base_height == 0) {
    return 1;
  }
  u32 fit = 1;
  SDL_Rect bounds{};
  if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &bounds) &&
      bounds.w > 0 && bounds.h > 0) {
    u32 fit_x = (u32)bounds.w / base_width;
    u32 fit_y = (u32)bounds.h / base_height;
    fit = fit_x < fit_y ? fit_x : fit_y;
    if (fit == 0) {
      fit = 1;
    }
  }
  return (requested == 0 || requested > fit) ? fit : requested;
}

// Refreshes the remembered windowed placement from the window. Fullscreen,
// minimized, and maximized states are skipped so their sizes never become the
// geometry a later windowed run reopens at.
static bool frontend_refresh_window_placement(Frontend* frontend) {
  if (!frontend || !frontend->window) {
    return false;
  }
  SDL_WindowFlags flags = SDL_GetWindowFlags(frontend->window);
  if ((flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED |
                SDL_WINDOW_MAXIMIZED)) != 0) {
    return false;
  }
  int x = 0, y = 0, width = 0, height = 0;
  if (SDL_GetWindowPosition(frontend->window, &x, &y) &&
      SDL_GetWindowSize(frontend->window, &width, &height) && width > 0 &&
      height > 0) {
    FrontendWindowPlacement next{true, x, y, (u32)width, (u32)height};
    FrontendWindowPlacement const& prev = frontend->window_placement;
    if (next.has_geometry != prev.has_geometry || next.x != prev.x ||
        next.y != prev.y || next.width != prev.width ||
        next.height != prev.height) {
      frontend->window_placement = next;
      return true;
    }
  }
  return false;
}

void frontend_window_geometry(Frontend* frontend,
                              FrontendWindowPlacement* out) {
  if (frontend && out) {
    *out = frontend->window_placement;
  }
}

bool frontend_consume_user_geometry_changed(Frontend* frontend) {
  if (!frontend || !frontend->user_geometry_changed) {
    return false;
  }
  frontend->user_geometry_changed = false;
  return true;
}

void frontend_set_scale(Frontend* frontend, u32 scale) {
  if (!frontend || !frontend->window || frontend->output_width == 0 ||
      frontend->output_height == 0) {
    return;
  }
  u32 effective = frontend_fit_scale(frontend->output_width,
                                     frontend->output_height, scale);
  SDL_SetWindowSize(frontend->window, (int)(frontend->output_width * effective),
                    (int)(frontend->output_height * effective));
  frontend_refresh_window_placement(frontend);
}

FrontendScaleRange frontend_scale_range(Frontend* frontend) {
  FrontendScaleRange range{};
  if (!frontend || frontend->output_width == 0 ||
      frontend->output_height == 0) {
    return range;
  }
  range.limit =
      frontend_fit_scale(frontend->output_width, frontend->output_height, 0);
  if (frontend->window) {
    int width = 0;
    int height = 0;
    if (SDL_GetWindowSize(frontend->window, &width, &height) && width > 0 &&
        height > 0) {
      u32 scale_x = (u32)width / frontend->output_width;
      u32 scale_y = (u32)height / frontend->output_height;
      u32 current = scale_x < scale_y ? scale_x : scale_y;
      if (current > range.limit) {
        current = range.limit;
      }
      if (current > 0) {
        range.current = current;
      }
    }
  }
  return range;
}

void frontend_set_fullscreen(Frontend* frontend, bool enabled) {
  if (frontend) {
    (void)SDL_SetWindowFullscreen(frontend->window, enabled);
    frontend_refresh_window_placement(frontend);
  }
}

void frontend_set_vsync(Frontend* frontend, bool enabled) {
  if (frontend && frontend->renderer) {
    (void)SDL_SetRenderVSync(frontend->renderer, enabled ? 1 : 0);
  }
}

static f32 frontend_volume_gain(u32 volume) {
  return volume > 100 ? 1.0f : (f32)volume / 100.0f;
}

void frontend_set_volume(Frontend* frontend, u32 volume) {
  if (!frontend) {
    return;
  }
  if (!frontend->audio_mutex) {
    frontend->volume = volume;
    return;
  }
  SDL_LockMutex(frontend->audio_mutex);
  frontend->volume = volume;
  if (frontend->audio) {
    (void)SDL_SetAudioStreamGain(frontend->audio,
                                 frontend_volume_gain(volume));
  }
  SDL_UnlockMutex(frontend->audio_mutex);
}

static void frontend_cancel_file_dialog(Frontend* frontend) {
  if (!frontend || !frontend->dialog) {
    return;
  }
  (void)frontend->dialog->kill();
  delete frontend->dialog;
  frontend->dialog = nullptr;
  frontend->dialog_on_file = nullptr;
  frontend->dialog_ctx = nullptr;
}

static void frontend_poll_file_dialog(Frontend* frontend) {
  if (!frontend || !frontend->dialog || !frontend->dialog->ready(0)) {
    return;
  }
  std::vector<std::string> files = frontend->dialog->result();
  delete frontend->dialog;
  frontend->dialog = nullptr;
  void (*on_file)(void*, Str) = frontend->dialog_on_file;
  void* ctx = frontend->dialog_ctx;
  frontend->dialog_on_file = nullptr;
  frontend->dialog_ctx = nullptr;
  frontend->present_dirty = true;
  Str path{};
  if (!files.empty() && !files[0].empty()) {
    path = str_from_cstr(files[0].c_str());
  }
  if (on_file) {
    on_file(ctx, path);
  }
}

// Portable File Dialogs takes a flat (name, patterns) list whose patterns are
// space-separated wildcards; the frontend API uses semicolon-separated
// extensions without dots or wildcards.
static std::string pfd_filter_patterns(char const* pattern) {
  std::string out;
  char const* cursor = pattern ? pattern : "";
  while (*cursor) {
    char const* end = cursor;
    while (*end && *end != ';') {
      end++;
    }
    std::string token(cursor, end);
    if (!token.empty()) {
      if (!out.empty()) {
        out.push_back(' ');
      }
      if (token == "*") {
        out += "*";
      } else {
        out += "*.";
        out += token;
      }
    }
    cursor = *end ? end + 1 : end;
  }
  return out;
}

void frontend_open_file_dialog(Frontend* frontend, char const* title,
                               FrontendFileFilter const* filters,
                               u32 filter_count,
                               void (*on_file)(void*, Str path), void* ctx) {
  if (!frontend || !on_file || frontend->dialog) {
    return;
  }

  std::vector<std::string> pfd_filters;
  for (u32 i = 0; i < filter_count; i++) {
    pfd_filters.push_back(filters[i].name ? filters[i].name : "");
    pfd_filters.push_back(pfd_filter_patterns(filters[i].pattern));
  }
  if (pfd_filters.empty()) {
    pfd_filters.push_back("All files");
    pfd_filters.push_back("*");
  }

  frontend->dialog_on_file = on_file;
  frontend->dialog_ctx = ctx;
  frontend->dialog =
      new pfd::open_file(title ? title : "Select file", "", pfd_filters);
}

static bool frontend_audio_prime(Frontend* frontend, u32 frames) {
  static const s16 silence[SPU_STAGE_FRAMES * FRONTEND_AUDIO_CHANNELS] = {};
  u32 remaining = frames;
  while (remaining > 0) {
    u32 chunk =
        remaining < (u32)SPU_STAGE_FRAMES ? remaining : (u32)SPU_STAGE_FRAMES;
    if (!SDL_PutAudioStreamData(
            frontend->audio, silence,
            (int)(chunk * FRONTEND_AUDIO_FRAME_BYTES))) {
      LOG_ERROR(Shell, "SDL_PutAudioStreamData failed during prime: {}",
                SDL_GetError());
      return false;
    }
    remaining -= chunk;
  }
  return true;
}

static void frontend_audio_reset_stats(Frontend* frontend) {
  frontend->audio_min_queued = ~0u;
  frontend->audio_max_queued = 0;
  frontend->audio_frames = 0;
  frontend->audio_empty_pushes = 0;
  frontend->audio_trims = 0;
  frontend->audio_trimmed_frames = 0;
  frontend->audio_requests = 0;
  frontend->audio_requested_frames = 0;
  frontend->audio_primed = false;
}

static void frontend_audio_open_locked(Frontend* frontend) {
  if (!frontend->sink || frontend->audio) {
    return;
  }
  SDL_AudioSpec spec{
      .format = SDL_AUDIO_S16,
      .channels = FRONTEND_AUDIO_CHANNELS,
      .freq = (int)FRONTEND_AUDIO_RATE,
  };

  frontend->audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                              &spec, nullptr, nullptr);
  if (!frontend->audio) {
    LOG_ERROR(Shell, "SDL_OpenAudioDeviceStream failed: {}", SDL_GetError());
    return;
  }
  (void)SDL_SetAudioStreamGain(frontend->audio,
                               frontend_volume_gain(frontend->volume));

  SDL_AudioSpec device_spec{};
  if (SDL_GetAudioStreamFormat(frontend->audio, nullptr, &device_spec)) {
    frontend->audio_dst_rate = device_spec.freq;
    frontend->audio_dst_frame_bytes = (int)SDL_AUDIO_FRAMESIZE(device_spec);
    frontend->audio_device_rate = device_spec.freq;
  } else {
    LOG_WARNING(Shell, "SDL_GetAudioStreamFormat failed: {}", SDL_GetError());
    frontend->audio_dst_rate = (int)FRONTEND_AUDIO_RATE;
    frontend->audio_dst_frame_bytes = (int)FRONTEND_AUDIO_FRAME_BYTES;
    frontend->audio_device_rate = 0;
  }

  frontend_audio_reset_stats(frontend);
  if (!frontend_audio_prime(frontend, FRONTEND_AUDIO_TARGET_FRAMES)) {
    SDL_DestroyAudioStream(frontend->audio);
    frontend->audio = nullptr;
    return;
  }
  if (!SDL_ResumeAudioStreamDevice(frontend->audio)) {
    LOG_ERROR(Shell, "SDL_ResumeAudioStreamDevice failed: {}", SDL_GetError());
    SDL_DestroyAudioStream(frontend->audio);
    frontend->audio = nullptr;
    return;
  }
  frontend->audio_driver = SDL_GetCurrentAudioDriver();
  // The queue query exists only while a playback device is open
  // (ps1_docs has no host layer; see openspec/specs/platform/host-audio).
  frontend->sink->queued = frontend_audio_queued_query;
}

void frontend_set_audio_enabled(Frontend* frontend, bool enabled) {
  if (!frontend || !frontend->audio_mutex || !enabled) {
    return;
  }
  SDL_LockMutex(frontend->audio_mutex);
  frontend_audio_open_locked(frontend);
  SDL_UnlockMutex(frontend->audio_mutex);
}

bool frontend_audio_active(Frontend* frontend) {
  if (!frontend || !frontend->audio_mutex) {
    return false;
  }
  SDL_LockMutex(frontend->audio_mutex);
  bool const active = frontend->audio != nullptr;
  SDL_UnlockMutex(frontend->audio_mutex);
  return active;
}

static void frontend_audio_close(Frontend* frontend) {
  if (!frontend->audio_mutex) {
    return;
  }
  SDL_LockMutex(frontend->audio_mutex);
  if (frontend->audio_stats && frontend->audio_frames > 0) {
    u32 minimum =
        frontend->audio_min_queued == ~0u ? 0 : frontend->audio_min_queued;
    LOG_INFO(Shell,
             "audio: frames={} depth={}..{} target={} empty_pushes={} trims={} "
             "trimmed_frames={} requests={} requested_frames={} driver={} "
             "device_rate={}",
             frontend->audio_frames, minimum, frontend->audio_max_queued,
             FRONTEND_AUDIO_TARGET_FRAMES, frontend->audio_empty_pushes,
             frontend->audio_trims, frontend->audio_trimmed_frames,
             frontend->audio_requests, frontend->audio_requested_frames,
             frontend->audio_driver ? frontend->audio_driver : "none",
             frontend->audio_device_rate);
  }
  if (frontend->audio) {
    SDL_DestroyAudioStream(frontend->audio);
    frontend->audio = nullptr;
  }
  if (frontend->sink) {
    frontend->sink->queued = nullptr;
  }
  SDL_UnlockMutex(frontend->audio_mutex);
}

// The source is intended for a 4:3 television, so widen narrow displays and
// derive the output height from the resulting width.
static void display_output_size(u32 frame_width, u32 frame_height, u32* width,
                                u32* height) {
  u32 wide = frame_height * 4 / 3;
  u32 out_width = frame_width > wide ? frame_width : wide;
  *width = out_width;
  *height = out_width * 3 / 4;
}

// Dear ImGui is initialized against the renderer so the shell can draw in
// window coordinates, the same space the game picture is fitted into.

static bool frontend_ui_init(Frontend* frontend) {
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ui_apply_style();

  ImGuiIO& io = ImGui::GetIO();
  // slopstation.ini is the application's file; ImGui must not create one of its
  // own.
  io.IniFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

  // Scale the shell with the window's pixel height, so a 4K desktop gets
  // proportionally larger text instead of 16 px on a huge screen. The height
  // already reflects the monitor's DPI, so this covers both.
  int pixel_width = 0;
  int pixel_height = 0;
  SDL_GetWindowSizeInPixels(frontend->window, &pixel_width, &pixel_height);
  f32 ui_scale = (f32)pixel_height / UI_SCALE_REFERENCE_HEIGHT;
  if (ui_scale < UI_SCALE_MIN) {
    ui_scale = UI_SCALE_MIN;
  }
  if (ui_scale > UI_SCALE_MAX) {
    ui_scale = UI_SCALE_MAX;
  }
  ui_load_fonts(frontend->arena, ui_scale);
  if (!ImGui_ImplSDL3_InitForSDLRenderer(frontend->window,
                                         frontend->renderer)) {
    LOG_ERROR(Shell, "ImGui_ImplSDL3_InitForSDLRenderer failed: {}",
              SDL_GetError());
    ImGui::DestroyContext();
    return false;
  }
  if (!ImGui_ImplSDLRenderer3_Init(frontend->renderer)) {
    LOG_ERROR(Shell, "ImGui_ImplSDLRenderer3_Init failed: {}", SDL_GetError());
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    return false;
  }
  frontend->imgui = true;
  return true;
}

static void frontend_ui_shutdown(Frontend* frontend) {
  if (!frontend->imgui) {
    return;
  }
  ImGui_ImplSDLRenderer3_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();
  frontend->imgui = false;
}

// The title names the build first: `SlopStation <version>` in the launcher and
// `SlopStation <version> | <game>` while a game runs.
static Str compose_title(Arena* arena, Str title) {
  Str prefix = str_concat(arena, str_from_cstr("SlopStation "),
                          str_from_cstr(options_version_string()));
  if (title.len == 0) {
    return prefix;
  }
  return str_concat(arena, str_concat(arena, prefix, str_from_cstr(" | ")),
                    title);
}

// One-writer/one-reader snapshot slots. A writer marks the sequence odd while
// copying the payload and advances it again when the copy is complete; a
// reader retries if the sequence changed or was odd.
template <class T>
static void seqlock_publish(SDL_AtomicInt* seq, T* payload, T const& value) {
  int current = SDL_GetAtomicInt(seq);
  SDL_SetAtomicInt(seq, current + 1);
  SDL_MemoryBarrierRelease();
  *payload = value;
  SDL_MemoryBarrierRelease();
  SDL_SetAtomicInt(seq, current + 2);
}

template <class T>
static T seqlock_read(SDL_AtomicInt* seq, T const* payload) {
  for (;;) {
    int first = SDL_GetAtomicInt(seq);
    if ((first & 1) != 0) {
      continue;
    }
    SDL_MemoryBarrierAcquire();
    T value = *payload;
    SDL_MemoryBarrierAcquire();
    int second = SDL_GetAtomicInt(seq);
    if (first == second) {
      return value;
    }
  }
}

static void snapshot_publish(PadSnapshotSlot* slot, PadState const& state) {
  seqlock_publish(&slot->seq, &slot->state, state);
}

static PadState snapshot_read(PadSnapshotSlot* slot) {
  return seqlock_read(&slot->seq, &slot->state);
}

static void feedback_publish(PadFeedbackSlot* slot, PadOutput output) {
  seqlock_publish(&slot->seq, &slot->output, output);
}

static PadOutput feedback_read(PadFeedbackSlot* slot) {
  return seqlock_read(&slot->seq, &slot->output);
}

static GamepadDevice* frontend_port_device(Frontend* frontend, u32 port) {
  for (u32 i = 0; i < frontend->device_count; i++) {
    if (frontend->devices[i].port == (s32)port) {
      return &frontend->devices[i];
    }
  }
  return nullptr;
}

static u32 frontend_id_index(Frontend* frontend, SDL_JoystickID id) {
  for (u32 i = 0; i < frontend->device_count; i++) {
    if (frontend->devices[i].id == id) {
      return i;
    }
  }
  return frontend->device_count;
}

static GamepadDevice* frontend_id_device(Frontend* frontend,
                                         SDL_JoystickID id) {
  u32 index = frontend_id_index(frontend, id);
  return index < frontend->device_count ? &frontend->devices[index] : nullptr;
}

static Str frontend_gamepad_identity(Arena* arena, SDL_Gamepad* gamepad,
                                     SDL_JoystickID id) {
  // Format: 32 hex digits of the SDL GUID, optionally followed by ':' and
  // hex-encoded serial bytes. The token is restricted to [0-9A-F:] so any
  // valid token survives the settings syntax unchanged.
  char* buffer = push_array(
      arena, char, CONTROLLER_GUID_HEX_LEN + 1 + CONTROLLER_SERIAL_HEX_LEN);
  SDL_GUID guid = SDL_GetGamepadGUIDForID(id);
  SDL_GUIDToString(guid, buffer, CONTROLLER_GUID_HEX_LEN + 1);
  iz length = CONTROLLER_GUID_HEX_LEN;
  char const* serial = SDL_GetGamepadSerial(gamepad);
  if (serial && serial[0] != '\0') {
    buffer[length++] = ':';
    char const* hex = "0123456789ABCDEF";
    for (u32 i = 0; serial[i] != '\0' && i < CONTROLLER_SERIAL_MAX_BYTES; i++) {
      u8 value = (u8)serial[i];
      buffer[length++] = hex[value >> 4];
      buffer[length++] = hex[value & 15u];
    }
  }
  return {buffer, length};
}

static void frontend_device_stop_rumble(GamepadDevice* device) {
  if (device->handle && device->rumbling) {
    (void)SDL_RumbleGamepad(device->handle, 0, 0, 0);
  }
  device->rumbling = false;
  device->last_rumble = {};
  device->rumble_refresh_ns = 0;
}

void frontend_stop_rumble(Frontend* frontend) {
  if (!frontend) {
    return;
  }
  for (u32 i = 0; i < frontend->device_count; i++) {
    frontend_device_stop_rumble(&frontend->devices[i]);
  }
}

static void frontend_auto_assign(Frontend* frontend) {
  bool used[FRONTEND_PORT_COUNT] = {false, false};
  for (u32 i = 0; i < frontend->device_count; i++) {
    if (frontend->devices[i].port >= 0 &&
        frontend->devices[i].port < (s32)FRONTEND_PORT_COUNT) {
      used[frontend->devices[i].port] = true;
    } else {
      frontend->devices[i].port = -1;
    }
  }

  // Saved identities claim their port first, then remaining devices fill free
  // ports in enumeration order.
  for (u32 port = 0; port < FRONTEND_PORT_COUNT; port++) {
    if (used[port] || frontend->saved_identity[port].len == 0) {
      continue;
    }
    for (u32 i = 0; i < frontend->device_count; i++) {
      GamepadDevice& device = frontend->devices[i];
      if (device.port < 0 &&
          str_equal_fold(device.identity, frontend->saved_identity[port])) {
        device.port = (s32)port;
        used[port] = true;
        break;
      }
    }
  }
  for (u32 i = 0; i < frontend->device_count; i++) {
    GamepadDevice& device = frontend->devices[i];
    if (device.port >= 0) {
      continue;
    }
    for (u32 port = 0; port < FRONTEND_PORT_COUNT; port++) {
      if (!used[port]) {
        device.port = (s32)port;
        used[port] = true;
        break;
      }
    }
  }
}

static void frontend_save_port_identities(Frontend* frontend) {
  for (u32 port = 0; port < FRONTEND_PORT_COUNT; port++) {
    GamepadDevice* device = frontend_port_device(frontend, port);
    frontend->saved_identity[port] =
        device ? str_clone(frontend->arena, device->identity) : Str{};
  }
}

static void frontend_load_gamepad_mappings(Frontend* frontend) {
  Str directory;
  if (!os_executable_dir(frontend->arena, &directory)) {
    return;
  }
  Str path = str_join(frontend->arena, directory,
                      str_from_cstr("gamecontrollerdb.txt"));
  char* path_c = str_to_cstr(frontend->arena, path);
  SDL_PathInfo info{};
  if (!SDL_GetPathInfo(path_c, &info)) {
    return; // optional file absent
  }
  int loaded = SDL_AddGamepadMappingsFromFile(path_c);
  if (loaded <= 0) {
    char const* reason = loaded < 0 ? SDL_GetError() : "no mappings found";
    LOG_WARNING(Shell, "could not load controller mappings from {}: {}", path,
                reason);
    return;
  }
  LOG_INFO(Shell, "loaded {} controller mappings from {}", loaded, path);
}

static bool frontend_add_gamepad(Frontend* frontend, SDL_JoystickID id) {
  if (!frontend->gamepads_ready ||
      frontend->device_count >= FRONTEND_GAMEPAD_LIMIT ||
      frontend_id_device(frontend, id)) {
    return false;
  }
  SDL_Gamepad* gamepad = SDL_OpenGamepad(id);
  if (!gamepad) {
    LOG_WARNING(Shell, "could not open gamepad: {}", SDL_GetError());
    return false;
  }
  GamepadDevice& device = frontend->devices[frontend->device_count++];
  device = {};
  device.handle = gamepad;
  device.id = id;
  device.port = -1;
  char const* name = SDL_GetGamepadName(gamepad);
  if (!name || name[0] == '\0') {
    name = "Gamepad";
  }
  device.name = str_clone(frontend->arena, str_from_cstr(name));
  device.identity = frontend_gamepad_identity(frontend->arena, gamepad, id);
  return true;
}

static void frontend_open_gamepads(Frontend* frontend) {
  if (!frontend->gamepads_ready) {
    return;
  }
  int count = 0;
  SDL_JoystickID* ids = SDL_GetGamepads(&count);
  if (ids) {
    for (int i = 0; i < count; i++) {
      (void)frontend_add_gamepad(frontend, ids[i]);
    }
    SDL_free(ids);
  }
  frontend_auto_assign(frontend);
}

static void frontend_remove_gamepad(Frontend* frontend, SDL_JoystickID id) {
  u32 index = frontend_id_index(frontend, id);
  if (index == frontend->device_count) {
    return;
  }
  frontend_device_stop_rumble(&frontend->devices[index]);
  if (frontend->devices[index].handle) {
    SDL_CloseGamepad(frontend->devices[index].handle);
  }
  for (u32 i = index; i + 1 < frontend->device_count; i++) {
    frontend->devices[i] = frontend->devices[i + 1];
  }
  frontend->device_count--;
  frontend->devices[frontend->device_count] = {};
  frontend_auto_assign(frontend);
  frontend_publish_inputs(frontend);
  frontend_apply_rumble(frontend);
}

static void frontend_destroy_unless(Frontend* frontend, bool keep) {
  if (!keep) {
    frontend_destroy(frontend);
  }
}

Frontend* frontend_create(Arena* arena, u32 scale, bool scale_requested,
                          FrontendWindowPlacement const* saved, Str title,
                          SpuAudioSink* sink,
                          FrontendControllerConfig const& controllers) {
  CHECK(arena);

  Str window_title = compose_title(arena, title);
  char* window_title_c = str_to_cstr(arena, window_title);

  Frontend* frontend = push_struct(arena, Frontend);
  frontend->arena = arena;
  SDL_SetAtomicInt(&frontend->stats_frames, 0);
  frontend->frame = push_array_no_zero(arena, u32, GPU_VRAM_PIXELS);
  for (u32 port = 0; port < FRONTEND_PORT_COUNT; port++) {
    SDL_SetAtomicInt(&frontend->snapshots[port].seq, 0);
    SDL_SetAtomicInt(&frontend->feedback[port].seq, 0);
    frontend->saved_identity[port] =
        controllers.saved_identity[port].len > 0
            ? str_clone(arena, controllers.saved_identity[port])
            : Str{};
  }
  frontend->rumble_enabled = controllers.rumble_enabled;
  frontend->present_dirty = true;

  // Before a machine exists the shell is sized against the default 320x240
  // base image; the first published frame adopts the real display area.
  display_output_size(FRONTEND_BASE_WIDTH, FRONTEND_BASE_HEIGHT,
                      &frontend->output_width, &frontend->output_height);
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
    LOG_ERROR(Shell, "SDL_Init failed: {}", SDL_GetError());
    return nullptr;
  }
  bool keep = false;
  DEFER({ frontend_destroy_unless(frontend, keep); });

  // Gamepads are optional: a host without the subsystem still runs the
  // window and keyboard play. Mappings load before any device is opened.
  if (SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
    frontend->gamepads_ready = true;
    frontend_load_gamepad_mappings(frontend);
    frontend_open_gamepads(frontend);
  } else {
    LOG_WARNING(Shell, "SDL gamepad subsystem unavailable: {}", SDL_GetError());
  }

  // Resolve the opening placement. Saved geometry wins unless this run
  // asked for a scale explicitly; the scale path sizes against the 320x240
  // placeholder base image, reduced to fit the usable desktop.
  u32 initial_width;
  u32 initial_height;
  s32 initial_x = (s32)SDL_WINDOWPOS_CENTERED;
  s32 initial_y = (s32)SDL_WINDOWPOS_CENTERED;
  bool const use_saved = saved && saved->has_geometry && saved->width > 0 &&
                         saved->height > 0 && !scale_requested;
  if (use_saved) {
    initial_width =
        saved->width < FRONTEND_BASE_WIDTH ? FRONTEND_BASE_WIDTH : saved->width;
    initial_height = saved->height < FRONTEND_BASE_HEIGHT ? FRONTEND_BASE_HEIGHT
                                                          : saved->height;

    // Keep the saved position only when the rect intersects some display;
    // otherwise recenter on the primary display at the clamped size.
    SDL_Rect matched{};
    bool have_match = false;
    int display_count = 0;
    SDL_DisplayID* displays = SDL_GetDisplays(&display_count);
    if (displays) {
      for (int index = 0; index < display_count; index++) {
        SDL_Rect bounds{};
        if (!SDL_GetDisplayUsableBounds(displays[index], &bounds) ||
            bounds.w <= 0 || bounds.h <= 0) {
          continue;
        }
        bool const intersects = (s64)saved->x < (s64)bounds.x + bounds.w &&
                                (s64)saved->x + initial_width > bounds.x &&
                                (s64)saved->y < (s64)bounds.y + bounds.h &&
                                (s64)saved->y + initial_height > bounds.y;
        if (intersects) {
          matched = bounds;
          have_match = true;
          break;
        }
      }
      SDL_free(displays);
    }
    SDL_Rect primary{};
    bool const have_primary =
        SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &primary) &&
        primary.w > 0 && primary.h > 0;
    SDL_Rect const* home =
        have_match ? &matched : (have_primary ? &primary : nullptr);
    if (home) {
      if (initial_width > (u32)home->w && home->w >= (int)FRONTEND_BASE_WIDTH) {
        initial_width = (u32)home->w;
      }
      if (initial_height > (u32)home->h &&
          home->h >= (int)FRONTEND_BASE_HEIGHT) {
        initial_height = (u32)home->h;
      }
      if (have_match) {
        initial_x = saved->x;
        initial_y = saved->y;
      } else {
        initial_x = initial_width < (u32)home->w
                        ? home->x + (s32)((u32)home->w - initial_width) / 2
                        : home->x;
        initial_y = initial_height < (u32)home->h
                        ? home->y + (s32)((u32)home->h - initial_height) / 2
                        : home->y;
      }
    } else {
      initial_x = saved->x;
      initial_y = saved->y;
    }
  } else {
    u32 const effective = frontend_fit_scale(frontend->output_width,
                                             frontend->output_height, scale);
    initial_width = frontend->output_width * effective;
    initial_height = frontend->output_height * effective;
  }

  SDL_PropertiesID window_props = SDL_CreateProperties();
  if (window_props == 0) {
    LOG_ERROR(Shell, "SDL_CreateProperties failed: {}", SDL_GetError());
    return nullptr;
  }
  (void)SDL_SetStringProperty(window_props, SDL_PROP_WINDOW_CREATE_TITLE_STRING,
                              window_title_c);
  (void)SDL_SetNumberProperty(window_props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER,
                              initial_width);
  (void)SDL_SetNumberProperty(
      window_props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, initial_height);
  (void)SDL_SetNumberProperty(window_props, SDL_PROP_WINDOW_CREATE_X_NUMBER,
                              initial_x);
  (void)SDL_SetNumberProperty(window_props, SDL_PROP_WINDOW_CREATE_Y_NUMBER,
                              initial_y);
  (void)SDL_SetBooleanProperty(window_props,
                               SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
  frontend->window = SDL_CreateWindowWithProperties(window_props);
  SDL_DestroyProperties(window_props);
  if (!frontend->window) {
    LOG_ERROR(Shell, "SDL_CreateWindowWithProperties failed: {}",
              SDL_GetError());
    return nullptr;
  }

  SDL_PropertiesID renderer_props = SDL_CreateProperties();
  if (renderer_props == 0) {
    LOG_ERROR(Shell, "SDL_CreateProperties failed: {}", SDL_GetError());
    return nullptr;
  }
  (void)SDL_SetPointerProperty(renderer_props,
                               SDL_PROP_RENDERER_CREATE_WINDOW_POINTER,
                               frontend->window);
  frontend->renderer = SDL_CreateRendererWithProperties(renderer_props);
  SDL_DestroyProperties(renderer_props);
  if (!frontend->renderer) {
    LOG_ERROR(Shell, "SDL_CreateRendererWithProperties failed: {}",
              SDL_GetError());
    return nullptr;
  }
  (void)SDL_SetRenderVSync(frontend->renderer, 1);

  // The window floor is fixed; it does not track the base image, so a
  // display-mode change can never grow the window. Below one whole multiple
  // of the base image the picture is fitted fractionally instead (see
  // frontend_present).
  (void)SDL_SetWindowMinimumSize(frontend->window, FRONTEND_BASE_WIDTH,
                                 FRONTEND_BASE_HEIGHT);
  frontend_refresh_window_placement(frontend);

  if (!frontend_ui_init(frontend)) {
    return nullptr;
  }
  frontend->texture = SDL_CreateTexture(
      frontend->renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
      GPU_VRAM_WIDTH, GPU_VRAM_HEIGHT);
  if (!frontend->texture) {
    LOG_ERROR(Shell, "SDL_CreateTexture failed: {}", SDL_GetError());
    return nullptr;
  }
  SDL_SetTextureScaleMode(frontend->texture, SDL_SCALEMODE_NEAREST);
  frontend->frame_mutex = SDL_CreateMutex();
  if (!frontend->frame_mutex) {
    LOG_ERROR(Shell, "SDL_CreateMutex failed: {}", SDL_GetError());
    return nullptr;
  }
  frontend->audio_mutex = SDL_CreateMutex();
  if (!frontend->audio_mutex) {
    LOG_ERROR(Shell, "SDL_CreateMutex failed: {}", SDL_GetError());
    return nullptr;
  }
  frontend->sink = sink;
  frontend->volume = 100;
  if (sink) {
    sink->push = frontend_audio_push;
    sink->queued = nullptr;
    sink->ctx = frontend;
  }

  keep = true;
  return frontend;
}

void frontend_destroy(Frontend* frontend) {
  if (!frontend) {
    return;
  }
  frontend_stop_worker(frontend);
  frontend_stop_rumble(frontend);
  frontend_cancel_file_dialog(frontend);
  for (u32 i = 0; i < frontend->device_count; i++) {
    if (frontend->devices[i].handle) {
      SDL_CloseGamepad(frontend->devices[i].handle);
      frontend->devices[i].handle = nullptr;
    }
  }
  frontend->device_count = 0;
  frontend->gamepads_ready = false;
  frontend_audio_close(frontend);
  if (frontend->sink) {
    frontend->sink->push = nullptr;
    frontend->sink->queued = nullptr;
    frontend->sink->ctx = nullptr;
    frontend->sink = nullptr;
  }
  if (frontend->audio_mutex) {
    SDL_DestroyMutex(frontend->audio_mutex);
    frontend->audio_mutex = nullptr;
  }
  frontend_ui_shutdown(frontend);
  if (frontend->frame_mutex) {
    SDL_DestroyMutex(frontend->frame_mutex);
    frontend->frame_mutex = nullptr;
  }
  if (frontend->texture) {
    SDL_DestroyTexture(frontend->texture);
    frontend->texture = nullptr;
  }
  if (frontend->renderer) {
    SDL_DestroyRenderer(frontend->renderer);
    frontend->renderer = nullptr;
  }
  if (frontend->window) {
    SDL_DestroyWindow(frontend->window);
    frontend->window = nullptr;
  }
  SDL_Quit();
}

bool frontend_wait(Frontend* frontend) {
  CHECK(frontend);

  frontend_poll_file_dialog(frontend);

  SDL_Event event;
  bool drained = false;
  if (SDL_WaitEventTimeout(&event, 100)) {
    for (;;) {
      drained = true;
      if (frontend->imgui) {
        ImGui_ImplSDL3_ProcessEvent(&event);
      }
      switch (event.type) {
      case SDL_EVENT_KEY_DOWN:
        frontend_note_key_down(frontend, event.key.scancode, event.key.repeat);
        break;
      case SDL_EVENT_DROP_FILE:
        if (frontend->on_drop && event.drop.data) {
          frontend->on_drop(frontend->drop_ctx, str_from_cstr(event.drop.data));
        }
        break;
      case SDL_EVENT_WINDOW_RESIZED:
      case SDL_EVENT_WINDOW_MOVED:
        if (frontend_refresh_window_placement(frontend)) {
          frontend->user_geometry_changed = true;
        }
        break;
      case SDL_EVENT_QUIT:
      case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        return false;
      case SDL_EVENT_USER:
        SDL_SetAtomicInt(&frontend->frame_event_pending, 0);
        break;
      case SDL_EVENT_GAMEPAD_ADDED:
        if (frontend_add_gamepad(frontend, event.gdevice.which)) {
          frontend_auto_assign(frontend);
        }
        break;
      case SDL_EVENT_GAMEPAD_REMOVED:
        frontend_remove_gamepad(frontend, event.gdevice.which);
        break;
      default:
        break;
      }
      if (!SDL_PollEvent(&event)) {
        break;
      }
    }
  }

  if (drained) {
    frontend->present_dirty = true;
  }
  frontend_poll_file_dialog(frontend);
  // Publish immediately after draining events so an input event is visible
  // to the next controller poll without waiting for presentation.
  frontend_publish_inputs(frontend);
  frontend_apply_rumble(frontend);
  return true;
}

PadState frontend_pad_state(Frontend* frontend, u32 port) {
  if (!frontend || port >= FRONTEND_PORT_COUNT) {
    return {};
  }
  return snapshot_read(&frontend->snapshots[port]);
}

void frontend_pad_output(Frontend* frontend, u32 port, PadOutput output) {
  if (!frontend || port >= FRONTEND_PORT_COUNT) {
    return;
  }
  feedback_publish(&frontend->feedback[port], output);
}

void frontend_set_gpu(Frontend* frontend, Gpu const* gpu) {
  if (frontend) {
    frontend->gpu = gpu;
  }
}

void frontend_set_title(Frontend* frontend, Str title) {
  if (!frontend) {
    return;
  }
  Str window_title = compose_title(frontend->arena, title);
  char* text = str_to_cstr(frontend->arena, window_title);
  SDL_SetWindowTitle(frontend->window, text);
}

void frontend_capture(Frontend* frontend) {
  CHECK(frontend);

  // Convert only the active rectangle so horizontally wrapping displays form
  // a contiguous image. PS1 display pixels are either RGB555 or three-byte
  // 24bpp, selected by GP1(08). ps1_docs/gpu/video-memory-vram.md
  GpuDisplayArea area = gpu_display_area(frontend->gpu);
  SDL_LockMutex(frontend->frame_mutex);
  for (u32 y = 0; y < area.height; y++) {
    gpu_display_row(frontend->gpu, area, y,
                    frontend->frame + (iz)y * area.width);
  }
  frontend->frame_width = area.width;
  frontend->frame_height = area.height;
  SDL_SetAtomicInt(&frontend->has_frame, 1);
  SDL_UnlockMutex(frontend->frame_mutex);

  SDL_AddAtomicInt(&frontend->stats_frames, 1);

  // One wake is enough: the presenter always takes the newest frame.
  if (SDL_GetAtomicInt(&frontend->frame_event_pending) == 0) {
    SDL_SetAtomicInt(&frontend->frame_event_pending, 1);
    SDL_Event event{};
    event.type = SDL_EVENT_USER;
    if (!SDL_PushEvent(&event)) {
      SDL_SetAtomicInt(&frontend->frame_event_pending, 0);
    }
  }
}

// Turns the published-frame counter into a rate for the shell status bar. Runs
// on the presenting thread every 500 ms, so the arithmetic stays off the
// emulation path.
static void frontend_stats_tick(Frontend* frontend) {
  u64 now = (u64)SDL_GetTicksNS();
  if (frontend->stats_last_ns == 0) {
    frontend->stats_last_ns = now;
    frontend->stats_last_frames =
        (u32)SDL_GetAtomicInt(&frontend->stats_frames);
    return;
  }
  u64 elapsed_ns = now - frontend->stats_last_ns;
  if (elapsed_ns < FRONTEND_STATS_INTERVAL_NS) {
    return;
  }
  u32 frames = (u32)SDL_GetAtomicInt(&frontend->stats_frames);
  u32 delta = frames - frontend->stats_last_frames;
  f64 seconds = (f64)elapsed_ns / (f64)NS_PER_SECOND;
  f64 fps = (f64)delta / seconds;
  f64 ms = delta ? seconds * 1000.0 / (f64)delta : 0.0;
  f64 audio_ms =
      (f64)frontend_audio_queued(frontend) * 1000.0 / (f64)FRONTEND_AUDIO_RATE;

  frontend->stats_fps = (f32)fps;
  frontend->stats_frame_ms = (f32)ms;
  frontend->stats_audio_ms = (f32)audio_ms;

  frontend->stats_last_ns = now;
  frontend->stats_last_frames = frames;
}

static SDL_FRect fit_destination_rect(u32 base_width, u32 base_height,
                                      u32 out_width, u32 out_height) {
  // Fit the picture into the window the user sized: the largest whole multiple
  // of the base image that fits, centered, or a fractional fit when the
  // window is smaller than one multiple.
  u32 const fit_x = out_width / base_width;
  u32 const fit_y = out_height / base_height;
  u32 const scale = fit_x < fit_y ? fit_x : fit_y;
  u32 dest_width = 0;
  u32 dest_height = 0;
  if (scale >= 1) {
    dest_width = base_width * scale;
    dest_height = base_height * scale;
  } else {
    f32 const fit_w = (f32)out_width / (f32)base_width;
    f32 const fit_h = (f32)out_height / (f32)base_height;
    f32 const fit = fit_w < fit_h ? fit_w : fit_h;
    dest_width = (u32)((f32)base_width * fit);
    dest_height = (u32)((f32)base_height * fit);
    if (dest_width == 0) {
      dest_width = 1;
    }
    if (dest_height == 0) {
      dest_height = 1;
    }
    if (dest_width > out_width) {
      dest_width = out_width;
    }
    if (dest_height > out_height) {
      dest_height = out_height;
    }
  }
  return SDL_FRect{(f32)((out_width - dest_width) / 2),
                   (f32)((out_height - dest_height) / 2), (f32)dest_width,
                   (f32)dest_height};
}

bool frontend_present(Frontend* frontend) {
  CHECK(frontend);

  if ((SDL_GetWindowFlags(frontend->window) & SDL_WINDOW_MINIMIZED) != 0) {
    return false;
  }
  // Nothing new to draw: skip the vsync-blocked present so the main thread
  // stays responsive to input instead of re-presenting the same picture.
  if (SDL_GetAtomicInt(&frontend->has_frame) == 0 && !frontend->present_dirty) {
    return true;
  }

  // Upload only a newly published frame. Without one the last uploaded frame
  // stays on the texture, so a paused or pre-boot window still presents the
  // shell over it.
  bool has_frame = false;
  u32 frame_width = 0;
  u32 frame_height = 0;

  SDL_LockMutex(frontend->frame_mutex);
  if (SDL_GetAtomicInt(&frontend->has_frame)) {
    // Clear before the upload so a frame published while this one is being
    // copied is not lost.
    SDL_SetAtomicInt(&frontend->has_frame, 0);
    has_frame = true;
    frame_width = frontend->frame_width;
    frame_height = frontend->frame_height;

    SDL_Rect lock_rect{0, 0, (int)frame_width, (int)frame_height};
    void* pixels = nullptr;
    int pitch = 0;
    if (!SDL_LockTexture(frontend->texture, &lock_rect, &pixels, &pitch)) {
      SDL_UnlockMutex(frontend->frame_mutex);
      LOG_ERROR(Shell, "SDL_LockTexture failed: {}", SDL_GetError());
      return false;
    }
    u32 const row_bytes = frame_width * (u32)sizeof(u32);
    if ((u32)pitch == row_bytes) {
      mem_copy(pixels, frontend->frame, (iz)frame_height * (iz)row_bytes);
    } else {
      for (u32 y = 0; y < frame_height; y++) {
        u8* dst = (u8*)pixels + (iz)y * (iz)pitch;
        u32 const* src = frontend->frame + (iz)y * frame_width;
        mem_copy(dst, src, (iz)row_bytes);
      }
    }
    SDL_UnlockTexture(frontend->texture);
    frontend->texture_width = frame_width;
    frontend->texture_height = frame_height;
    frontend->has_content = true;
  }
  SDL_UnlockMutex(frontend->frame_mutex);

  if (has_frame) {
    // The base image changed or not, the window stays exactly where the
    // user put it; the destination rect below re-fits the picture.
    display_output_size(frame_width, frame_height, &frontend->output_width,
                        &frontend->output_height);
  }

  SDL_SetRenderDrawColor(frontend->renderer, 0, 0, 0, 255);
  SDL_RenderClear(frontend->renderer);
  if (frontend->has_content) {
    SDL_FRect src_rect{0.0f, 0.0f, (float)frontend->texture_width,
                       (float)frontend->texture_height};
    int out_width = 0;
    int out_height = 0;
    bool const have_output =
        SDL_GetRenderOutputSize(frontend->renderer, &out_width, &out_height) &&
        out_width > 0 && out_height > 0;
    if (have_output && frontend->output_width > 0 &&
        frontend->output_height > 0) {
      // Fit the picture into the window the user sized, centered.
      SDL_FRect dest_rect =
          fit_destination_rect(frontend->output_width, frontend->output_height,
                               (u32)out_width, (u32)out_height);
      SDL_RenderTexture(frontend->renderer, frontend->texture, &src_rect,
                        &dest_rect);
    } else {
      SDL_RenderTexture(frontend->renderer, frontend->texture, &src_rect,
                        nullptr);
    }
  }

  if (frontend->imgui) {
    // The shell is laid out in window coordinates, the same space the
    // game pass just rendered into, so no presentation switch is needed.
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    if (frontend->ui_draw) {
      frontend->ui_draw(frontend->ui_ctx);
    }
    ImGui::Render();
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(),
                                          frontend->renderer);
  }

  SDL_RenderPresent(frontend->renderer);
  frontend->present_dirty = false;
  frontend_stats_tick(frontend);
  return true;
}

void frontend_invalidate(Frontend* frontend) {
  if (frontend) {
    frontend->present_dirty = true;
  }
}

u64 frontend_now_ns() { return (u64)SDL_GetTicksNS(); }

static u16 frontend_keyboard_buttons(Frontend* frontend) {
  CHECK(frontend);

  // While the shell wants the keyboard (a menu open, a path being typed) the
  // keyboard half reads as released, so arrow keys do not also drive the
  // game. Gamepad input is not suppressed by keyboard focus.
  if (frontend->imgui && ImGui::GetIO().WantCaptureKeyboard) {
    frontend_clear_key_latches(frontend);
    return PAD_BUTTONS_RELEASED;
  }

  // SDL_PumpEvents runs inside frontend_wait, so this is the state from the
  // most recent event pump. The core samples it once per controller poll.
  bool const* keys = SDL_GetKeyboardState(nullptr);
  u64 const now = (u64)SDL_GetTicksNS();
  u16 buttons = PAD_BUTTONS_RELEASED;
  for (u32 i = 0; i < KEYBOARD_BUTTON_COUNT; i++) {
    u64& until_ns = frontend->keyboard_latch_until[i];
    bool held = keys[KEYBOARD_BUTTON_MAP[i].scancode];
    bool latched = until_ns > now;
    if (!latched) {
      until_ns = 0;
    }
    if (held || latched) {
      buttons &= (u16)~KEYBOARD_BUTTON_MAP[i].pad_button;
    }
  }
  return buttons;
}

struct MappedStick {
  u8 x = PAD_ANALOG_CENTER;
  u8 y = PAD_ANALOG_CENTER;
  f32 direction_x = 0.0f;
  f32 direction_y = 0.0f;
};

static u8 map_stick_axis(f32 direction) {
  // PS1 ADC range is 00h at left/up, 80h centered, FFh at right/down.
  constexpr s32 PAD_ANALOG_MAX = 255;
  f32 scaled = direction * (direction < 0.0f ? 128.0f : 127.0f);
  s32 value = PAD_ANALOG_CENTER + (s32)std::lroundf(scaled);
  if (value < 0) {
    value = 0;
  }
  if (value > PAD_ANALOG_MAX) {
    value = PAD_ANALOG_MAX;
  }
  return (u8)value;
}

static MappedStick map_stick(Sint16 axis_x, Sint16 axis_y) {
  constexpr f32 DEADZONE = 0.12f;
  f32 x = (f32)axis_x / 32767.0f;
  f32 y = (f32)axis_y / 32767.0f;
  f32 magnitude = std::sqrt(x * x + y * y);
  MappedStick stick{};
  if (magnitude <= DEADZONE) {
    return stick;
  }
  f32 scaled = (magnitude - DEADZONE) / (1.0f - DEADZONE);
  if (scaled > 1.0f) {
    scaled = 1.0f;
  }
  f32 inverse = scaled / magnitude;
  f32 nx = x * inverse;
  f32 ny = y * inverse;
  stick.direction_x = nx;
  stick.direction_y = ny;
  stick.x = map_stick_axis(nx);
  stick.y = map_stick_axis(ny);
  return stick;
}

static PadState frontend_sample_pad(Frontend* frontend, u32 port) {
  PadState state{};
  state.analog_generation = frontend->analog_generation[port];
  if (port == 0) {
    state.buttons = frontend_keyboard_buttons(frontend);
  }

  GamepadDevice* device = frontend_port_device(frontend, port);
  if (!device || !device->handle) {
    return state;
  }
  SDL_Gamepad* gamepad = device->handle;
  u16 buttons = state.buttons;
  auto press = [&](SDL_GamepadButton button, u16 pad_bit) {
    if (SDL_GetGamepadButton(gamepad, button)) {
      buttons &= (u16)~pad_bit;
    }
  };

  // Positional mapping: SDL's face buttons name physical positions, not
  // vendor glyphs.
  // ps1_docs/sio/controllersandmemorycards/controllers-standard-digital-analog-controllers.md
  press(SDL_GAMEPAD_BUTTON_SOUTH, PAD_BUTTON_CROSS);
  press(SDL_GAMEPAD_BUTTON_EAST, PAD_BUTTON_CIRCLE);
  press(SDL_GAMEPAD_BUTTON_WEST, PAD_BUTTON_SQUARE);
  press(SDL_GAMEPAD_BUTTON_NORTH, PAD_BUTTON_TRIANGLE);
  press(SDL_GAMEPAD_BUTTON_BACK, PAD_BUTTON_SELECT);
  press(SDL_GAMEPAD_BUTTON_START, PAD_BUTTON_START);
  press(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, PAD_BUTTON_L1);
  press(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PAD_BUTTON_R1);
  press(SDL_GAMEPAD_BUTTON_DPAD_UP, PAD_BUTTON_UP);
  press(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, PAD_BUTTON_RIGHT);
  press(SDL_GAMEPAD_BUTTON_DPAD_DOWN, PAD_BUTTON_DOWN);
  press(SDL_GAMEPAD_BUTTON_DPAD_LEFT, PAD_BUTTON_LEFT);
  press(SDL_GAMEPAD_BUTTON_LEFT_STICK, PAD_BUTTON_L3);
  press(SDL_GAMEPAD_BUTTON_RIGHT_STICK, PAD_BUTTON_R3);

  // Trigger axes are 0..32767; half travel is the digital shoulder press.
  if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >=
      TRIGGER_PRESS_THRESHOLD) {
    buttons &= (u16)~PAD_BUTTON_L2;
  }
  if (SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >=
      TRIGGER_PRESS_THRESHOLD) {
    buttons &= (u16)~PAD_BUTTON_R2;
  }

  MappedStick left =
      map_stick(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX),
                SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTY));
  MappedStick right =
      map_stick(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTX),
                SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTY));
  state.left_x = left.x;
  state.left_y = left.y;
  state.right_x = right.x;
  state.right_y = right.y;

  // In digital mode the left stick also drives the D-pad so digital games are
  // playable with the stick; in analog mode directions stay on the D-pad.
  PadOutput output = feedback_read(&frontend->feedback[port]);
  if (!output.analog) {
    if (left.direction_x <= -STICK_DIGITAL_THRESHOLD) {
      buttons &= (u16)~PAD_BUTTON_LEFT;
    }
    if (left.direction_x >= STICK_DIGITAL_THRESHOLD) {
      buttons &= (u16)~PAD_BUTTON_RIGHT;
    }
    if (left.direction_y <= -STICK_DIGITAL_THRESHOLD) {
      buttons &= (u16)~PAD_BUTTON_UP;
    }
    if (left.direction_y >= STICK_DIGITAL_THRESHOLD) {
      buttons &= (u16)~PAD_BUTTON_DOWN;
    }
  }
  state.buttons = buttons;
  return state;
}

static void frontend_publish_inputs(Frontend* frontend) {
  for (u32 port = 0; port < FRONTEND_PORT_COUNT; port++) {
    PadState state = frontend_sample_pad(frontend, port);
    snapshot_publish(&frontend->snapshots[port], state);
  }
}

static void frontend_apply_rumble(Frontend* frontend) {
  for (u32 port = 0; port < FRONTEND_PORT_COUNT; port++) {
    GamepadDevice* device = frontend_port_device(frontend, port);
    if (!device || !device->handle) {
      continue;
    }
    PadOutput output = feedback_read(&frontend->feedback[port]);
    if (!frontend->rumble_enabled || (output.large == 0 && !output.small)) {
      frontend_device_stop_rumble(device);
      continue;
    }
    u64 now = (u64)SDL_GetTicksNS();
    bool changed = output.large != device->last_rumble.large ||
                   output.small != device->last_rumble.small;
    if (!changed && device->rumble_refresh_ns != 0 &&
        now - device->rumble_refresh_ns < FRONTEND_RUMBLE_REFRESH_NS) {
      continue;
    }
    Uint16 low = (Uint16)((u32)output.large * RUMBLE_LARGE_TO_U16_SCALE);
    Uint16 high = output.small ? RUMBLE_HIGH_STRENGTH : 0u;
    bool ok = SDL_RumbleGamepad(device->handle, low, high,
                                FRONTEND_RUMBLE_REFRESH_MS);
    device->rumbling = ok;
    device->last_rumble = output;
    device->rumble_refresh_ns = now;
  }
}

u32 frontend_gamepad_list(Frontend* frontend, FrontendGamepadInfo* out,
                          u32 capacity) {
  if (!frontend || !out) {
    return 0;
  }
  u32 count = 0;
  for (u32 i = 0; i < frontend->device_count && count < capacity; i++) {
    GamepadDevice const& device = frontend->devices[i];
    out[count++] = {device.id, device.name, device.identity, device.port};
  }
  return count;
}

bool frontend_assign_gamepad(Frontend* frontend, u32 device_id, s32 port) {
  if (!frontend || port < -1 || port >= (s32)FRONTEND_PORT_COUNT) {
    return false;
  }
  GamepadDevice* device =
      frontend_id_device(frontend, (SDL_JoystickID)device_id);
  if (!device) {
    return false;
  }
  s32 old_port = device->port;
  if (old_port == port) {
    return true;
  }
  if (port < 0) {
    frontend_device_stop_rumble(device);
    device->port = -1;
  } else {
    GamepadDevice* occupant = frontend_port_device(frontend, (u32)port);
    if (occupant) {
      frontend_device_stop_rumble(occupant);
      occupant->port = old_port;
    }
    frontend_device_stop_rumble(device);
    device->port = port;
  }
  frontend_save_port_identities(frontend);
  frontend_publish_inputs(frontend);
  frontend_apply_rumble(frontend);
  return true;
}

bool frontend_pad_status(Frontend* frontend, u32 port,
                         FrontendPadStatus* status) {
  if (!frontend || !status || port >= FRONTEND_PORT_COUNT) {
    return false;
  }
  PadOutput output = feedback_read(&frontend->feedback[port]);
  status->analog = output.analog;
  status->mode_locked = output.mode_locked;
  return true;
}

void frontend_pad_request_analog(Frontend* frontend, u32 port) {
  if (!frontend || port >= FRONTEND_PORT_COUNT) {
    return;
  }
  frontend->analog_generation[port]++;
  frontend_publish_inputs(frontend);
}

void frontend_set_rumble_enabled(Frontend* frontend, bool enabled) {
  if (!frontend) {
    return;
  }
  frontend->rumble_enabled = enabled;
  if (enabled) {
    frontend_apply_rumble(frontend);
  } else {
    frontend_stop_rumble(frontend);
  }
}

void frontend_reset_pad_feedback(Frontend* frontend) {
  if (!frontend) {
    return;
  }
  frontend_clear_key_latches(frontend);
  frontend_stop_rumble(frontend);
  for (u32 port = 0; port < FRONTEND_PORT_COUNT; port++) {
    feedback_publish(&frontend->feedback[port], PadOutput{});
  }
}

void frontend_pace(u64 deadline_ns) {
  u64 now = (u64)SDL_GetTicksNS();
  if (now >= deadline_ns) {
    return;
  }
  SDL_DelayPrecise(deadline_ns - now);
}

bool frontend_start_worker(Frontend* frontend, FrontendWorkerFn fn,
                           void* data) {
  CHECK(frontend);
  CHECK(fn);
  SDL_SetAtomicInt(&frontend->failed, 0);
  SDL_SetAtomicInt(&frontend->running, 1);
  frontend->worker = SDL_CreateThread(fn, "slopstation-emulation", data);
  if (!frontend->worker) {
    SDL_SetAtomicInt(&frontend->running, 0);
    return false;
  }
  return true;
}

void frontend_stop_worker(Frontend* frontend) {
  if (!frontend) {
    return;
  }
  SDL_SetAtomicInt(&frontend->running, 0);
  if (frontend->worker) {
    SDL_WaitThread(frontend->worker, nullptr);
    frontend->worker = nullptr;
  }
  frontend_clear_key_latches(frontend);
  frontend_stop_rumble(frontend);
}

bool frontend_running(Frontend* frontend) {
  return frontend && SDL_GetAtomicInt(&frontend->running) != 0;
}

bool frontend_failed(Frontend* frontend) {
  return frontend && SDL_GetAtomicInt(&frontend->failed) != 0;
}

void frontend_fail(Frontend* frontend) {
  if (!frontend) {
    return;
  }
  SDL_SetAtomicInt(&frontend->failed, 1);
  SDL_Event event{};
  event.type = SDL_EVENT_USER;
  SDL_PushEvent(&event);
}
