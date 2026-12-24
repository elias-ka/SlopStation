#include "settings.h"

#include "parse.h"
#include "str_format.h"

#include <format>
#include <string>

static constexpr u32 SETTINGS_SCALE_MAX = 8;
static constexpr s32 SETTINGS_WINDOW_COORD_MAX = 16384;
static constexpr u32 SETTINGS_WINDOW_SIZE_MAX = 16384;
static constexpr u32 SETTINGS_VOLUME_MAX = 100;

static bool is_trim_char(char c) {
  return c == ' ' || c == '\t' || c == '\r';
}

static Str trim(Str s) {
  while (s.len > 0 && is_trim_char(s.data[0])) {
    s.data++;
    s.len--;
  }
  while (s.len > 0 && is_trim_char(s.data[s.len - 1])) {
    s.len--;
  }
  return s;
}

static bool name_is(Str s, char const* name) {
  return str_equal_fold(s, str_from_cstr(name));
}

static iz find_char(Str s, char ch) {
  for (iz i = 0; i < s.len; i++) {
    if (s.data[i] == ch) {
      return i;
    }
  }
  return -1;
}

static void add_warning(Arena* arena, Str* warnings, std::string_view line) {
  Str text = {line.data(), (iz)line.size()};
  iz old_len = warnings->len;
  iz len = old_len + text.len + 1;
  char* data = (char*)push_bytes(arena, len);
  mem_copy(data, warnings->data, old_len);
  mem_copy(data + old_len, text.data, text.len);
  data[len - 1] = '\n';
  *warnings = {data, len};
}

static bool parse_bool(Str value, bool* out) {
  if (str_equal_fold(value, "1") || str_equal_fold(value, "true") ||
      str_equal_fold(value, "on")) {
    *out = true;
    return true;
  }
  if (str_equal_fold(value, "0") || str_equal_fold(value, "false") ||
      str_equal_fold(value, "off")) {
    *out = false;
    return true;
  }
  return false;
}

// Parses an `enabled = <bool>` key into its inverted `no_*` option field.
static bool parse_disabled_flag(Str value, bool* disabled) {
  bool enabled = true;
  if (!parse_bool(value, &enabled)) {
    return false;
  }
  *disabled = !enabled;
  return true;
}

static bool parse_region(Str value, ConsoleRegion* region, bool* region_set) {
  if (str_equal_fold(value, "auto")) {
    *region_set = false;
    return true;
  }
  *region_set = true;
  if (str_equal_fold(value, "america") || str_equal_fold(value, "ntsc-u")) {
    *region = ConsoleRegion::America;
    return true;
  }
  if (str_equal_fold(value, "europe") || str_equal_fold(value, "pal")) {
    *region = ConsoleRegion::Europe;
    return true;
  }
  if (str_equal_fold(value, "japan") || str_equal_fold(value, "ntsc-j")) {
    *region = ConsoleRegion::Japan;
    return true;
  }
  *region_set = false;
  return false;
}

template <class T>
static bool parse_three_way_mode(Str value, T off, T on, T auto_value,
                                 T* out) {
  if (str_equal_fold(value, "off")) {
    *out = off;
    return true;
  }
  if (str_equal_fold(value, "on")) {
    *out = on;
    return true;
  }
  if (str_equal_fold(value, "auto")) {
    *out = auto_value;
    return true;
  }
  return false;
}

static bool is_hex_digit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

static bool all_hex_digits(Str s) {
  for (iz i = 0; i < s.len; i++) {
    if (!is_hex_digit(s.data[i])) {
      return false;
    }
  }
  return true;
}

static constexpr iz CONTROLLER_GUID_HEX_LEN = 32;
static constexpr iz CONTROLLER_IDENTITY_PREFIX_LEN = CONTROLLER_GUID_HEX_LEN + 1;
static constexpr iz CONTROLLER_SERIAL_MIN_HEX_LEN = 2;

static bool parse_controller_identity(Str value, Str* out) {
  if (value.len == 0) {
    *out = {};
    return true;
  }
  // SDL controller identity: 32 hex GUID digits and an optional colon plus
  // hex-encoded serial bytes. Anything else is a damaged value.
  if (value.len < CONTROLLER_GUID_HEX_LEN ||
      !all_hex_digits(str_take_head(value, CONTROLLER_GUID_HEX_LEN))) {
    return false;
  }
  if (value.len == CONTROLLER_GUID_HEX_LEN) {
    *out = value;
    return true;
  }
  if (value.data[CONTROLLER_GUID_HEX_LEN] != ':' ||
      value.len < CONTROLLER_IDENTITY_PREFIX_LEN + CONTROLLER_SERIAL_MIN_HEX_LEN ||
      ((value.len - CONTROLLER_IDENTITY_PREFIX_LEN) & 1) != 0) {
    return false;
  }
  if (!all_hex_digits(str_cut_head(value, CONTROLLER_IDENTITY_PREFIX_LEN))) {
    return false;
  }
  *out = value;
  return true;
}

static Str clone_cstr(Arena* arena, Str s) {
  char* text = push_array(arena, char, s.len + 1);
  mem_copy(text, s.data, s.len);
  text[s.len] = '\0';
  return {text, s.len};
}

// Applies one key. `section` is the current [section] header. Returns false
// when the value could not be parsed so the caller can report it.
static bool apply_value(Arena* arena, Options* options, RecentMedia* recent,
                        Str section, Str key, Str value) {
  if (name_is(section, "paths")) {
    if (name_is(key, "bios")) {
      options->bios = value;
      return true;
    }
    if (name_is(key, "disc")) {
      options->cd = value;
      return true;
    }
    if (name_is(key, "exe")) {
      options->exe = value;
      return true;
    }
    return true; // unknown key in a known section is ignored
  }

  if (name_is(section, "recent")) {
    u32 index = 0;
    if (!parse_u32_range(key, 0, SETTINGS_RECENT_LIMIT - 1, &index)) {
      return false;
    }
    // The launcher hands these to ImGui, which wants NUL-terminated labels.
    recent->paths[index] = clone_cstr(arena, value);
    if (recent->count < index + 1) {
      recent->count = index + 1;
    }
    return true;
  }

  if (name_is(section, "video")) {
    if (name_is(key, "scale")) {
      // Legacy key: sizes the first window when no geometry is saved yet.
      // No longer written back; window_* below supersedes it.
      return parse_u32_range(value, 0, SETTINGS_SCALE_MAX, &options->scale);
    }
    if (name_is(key, "window_x")) {
      return parse_i32_range(value, -SETTINGS_WINDOW_COORD_MAX,
                             SETTINGS_WINDOW_COORD_MAX, &options->window_x);
    }
    if (name_is(key, "window_y")) {
      return parse_i32_range(value, -SETTINGS_WINDOW_COORD_MAX,
                             SETTINGS_WINDOW_COORD_MAX, &options->window_y);
    }
    if (name_is(key, "window_width")) {
      if (!parse_u32_range(value, 1, SETTINGS_WINDOW_SIZE_MAX,
                           &options->window_width)) {
        return false;
      }
      options->window_geometry_set = options->window_height > 0;
      return true;
    }
    if (name_is(key, "window_height")) {
      if (!parse_u32_range(value, 1, SETTINGS_WINDOW_SIZE_MAX,
                           &options->window_height)) {
        return false;
      }
      options->window_geometry_set = options->window_width > 0;
      return true;
    }
    if (name_is(key, "fullscreen")) {
      return parse_bool(value, &options->fullscreen);
    }
    if (name_is(key, "vsync")) {
      return parse_bool(value, &options->vsync);
    }
    return true;
  }

  if (name_is(section, "audio")) {
    if (name_is(key, "enabled")) {
      return parse_disabled_flag(value, &options->no_audio);
    }
    if (name_is(key, "volume")) {
      return parse_u32_range(value, 0, SETTINGS_VOLUME_MAX, &options->volume);
    }
    return true;
  }

  if (name_is(section, "emulation")) {
    if (name_is(key, "region")) {
      return parse_region(value, &options->region, &options->region_set);
    }
    if (name_is(key, "jit")) {
      return parse_three_way_mode(value, JitMode::Off, JitMode::On,
                                  JitMode::Auto, &options->jit);
    }
    if (name_is(key, "fastmem")) {
      return parse_three_way_mode(value, FastmemMode::Off, FastmemMode::On,
                                  FastmemMode::Auto, &options->fastmem);
    }
    if (name_is(key, "fast_boot")) {
      return parse_bool(value, &options->fast_boot);
    }
    if (name_is(key, "cache")) {
      return parse_disabled_flag(value, &options->no_cache);
    }
    return true;
  }

  if (name_is(section, "cards")) {
    if (name_is(key, "card0")) {
      options->card0 = value;
      return true;
    }
    if (name_is(key, "card1")) {
      options->card1 = value;
      return true;
    }
    return true;
  }

  if (name_is(section, "controllers")) {
    if (name_is(key, "port1")) {
      return parse_controller_identity(value, &options->controller[0]);
    }
    if (name_is(key, "port2")) {
      return parse_controller_identity(value, &options->controller[1]);
    }
    if (name_is(key, "rumble")) {
      return parse_bool(value, &options->rumble_enabled);
    }
    return true;
  }
  return true;
}

void settings_load(Arena* arena, Str path, Options* options,
                   RecentMedia* recent, Str* warnings) {
  if (warnings) {
    *warnings = {};
  }
  if (!options || !recent || !warnings || path.len == 0 || !file_exists(path)) {
    return;
  }

  Str data;
  if (!file_read(arena, path, &data)) {
    add_warning(arena, warnings, std::format("could not read {}", path));
    return;
  }

  Str section{};
  iz pos = 0;
  u32 line_number = 0;
  while (pos < data.len) {
    line_number++;
    iz end = pos;
    while (end < data.len && data.data[end] != '\n') {
      end++;
    }
    Str line = trim(str_take_head(str_cut_head(data, pos), end - pos));
    pos = end + 1;

    if (line.len == 0 || line.data[0] == '#' || line.data[0] == ';') {
      continue;
    }
    if (line.data[0] == '[') {
      iz close = find_char(line, ']');
      section = close < 0
                    ? Str{}
                    : trim(str_take_head(str_cut_head(line, 1), close - 1));
      continue;
    }

    iz equals = find_char(line, '=');
    if (equals < 0) {
      add_warning(arena, warnings,
                  std::format("line {}: ignored", line_number));
      continue;
    }
    Str key = trim(str_take_head(line, equals));
    Str value = trim(str_cut_head(line, equals + 1));

    if (!apply_value(arena, options, recent, section, key, value)) {
      add_warning(arena, warnings,
                  std::format("line {}: bad value for {}", line_number, key));
    }
  }
}

static char const* region_text(Options const& options) {
  if (!options.region_set) {
    return "auto";
  }
  switch (options.region) {
  case ConsoleRegion::America:
    return "america";
  case ConsoleRegion::Europe:
    return "europe";
  case ConsoleRegion::Japan:
    return "japan";
  }
  return "auto";
}

static char const* jit_text(JitMode mode) {
  switch (mode) {
  case JitMode::Off:
    return "off";
  case JitMode::On:
    return "on";
  case JitMode::Auto:
    return "auto";
  }
  return "auto";
}

static char const* fastmem_text(FastmemMode mode) {
  switch (mode) {
  case FastmemMode::Off:
    return "off";
  case FastmemMode::On:
    return "on";
  case FastmemMode::Auto:
    return "auto";
  }
  return "auto";
}

template <class T>
static void append_setting(std::string& text, char const* key, T const& value) {
  text += std::format("{} = {}\n", key, value);
}

static void append_setting(std::string& text, u32 key, Str value) {
  text += std::format("{} = {}\n", key, value);
}

static bool settings_save_fail(Str* error, char const* message) {
  if (error) {
    *error = str_from_cstr(message);
  }
  return false;
}

bool settings_save(Arena* arena, Str path, Options const& options,
                   RecentMedia const& recent, Str* error) {
  if (error) {
    *error = {};
  }
  if (path.len == 0) {
    return false;
  }

  std::string text;
  text += "# SlopStation settings. Written by the application when a setting "
          "changes.\n";
  text += "[paths]\n";
  append_setting(text, "bios", options.bios);
  append_setting(text, "disc", options.cd);
  append_setting(text, "exe", options.exe);

  text += "\n[recent]\n";
  for (u32 i = 0; i < recent.count && i < SETTINGS_RECENT_LIMIT; i++) {
    append_setting(text, i, recent.paths[i]);
  }

  text += "\n[video]\n";
  if (options.window_geometry_set) {
    append_setting(text, "window_x", options.window_x);
    append_setting(text, "window_y", options.window_y);
    append_setting(text, "window_width", options.window_width);
    append_setting(text, "window_height", options.window_height);
  }
  append_setting(text, "fullscreen", options.fullscreen ? 1 : 0);
  append_setting(text, "vsync", options.vsync ? 1 : 0);

  text += "\n[audio]\n";
  append_setting(text, "enabled", options.no_audio ? 0 : 1);
  append_setting(text, "volume", options.volume);

  text += "\n[emulation]\n";
  append_setting(text, "region", region_text(options));
  append_setting(text, "jit", jit_text(options.jit));
  append_setting(text, "fastmem", fastmem_text(options.fastmem));
  append_setting(text, "fast_boot", options.fast_boot ? 1 : 0);
  append_setting(text, "cache", options.no_cache ? 0 : 1);

  text += "\n[cards]\n";
  append_setting(text, "card0", options.card0);
  append_setting(text, "card1", options.card1);

  text += "\n[controllers]\n";
  append_setting(text, "port1", options.controller[0]);
  append_setting(text, "port2", options.controller[1]);
  append_setting(text, "rumble", options.rumble_enabled ? 1 : 0);

  Str temp = str_concat(arena, path, str_from_cstr(".tmp"));
  if (!file_write(temp, (u8 const*)text.data(), (iz)text.size())) {
    return settings_save_fail(error, "could not write the settings file");
  }
  if (!os_file_replace(temp, path)) {
    return settings_save_fail(error, "could not replace the settings file");
  }
  return true;
}

void settings_recent_add(Arena* arena, RecentMedia* recent, Str path) {
  if (!recent || path.len == 0) {
    return;
  }
  Str stored = clone_cstr(arena, path);

  u32 kept = 0;
  u32 count = recent->count > SETTINGS_RECENT_LIMIT ? SETTINGS_RECENT_LIMIT
                                                    : recent->count;
  for (u32 i = 0; i < count; i++) {
    if (str_equal_fold(recent->paths[i], stored)) {
      continue;
    }
    recent->paths[kept++] = recent->paths[i];
  }
  if (kept == SETTINGS_RECENT_LIMIT) {
    kept = SETTINGS_RECENT_LIMIT - 1;
  }
  for (u32 i = kept; i > 0; i--) {
    recent->paths[i] = recent->paths[i - 1];
  }
  recent->paths[0] = stored;
  recent->count = kept + 1;
}

Str settings_default_path(Arena* arena) {
  Str dir;
  if (!os_executable_dir(arena, &dir)) {
    return {};
  }
  return str_join(arena, dir, str_from_cstr("slopstation.ini"));
}
