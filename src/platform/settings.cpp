#include "settings.h"

#include "parse.h"
#include "str_format.h"

#include <format>
#include <string>

static Str trim(Str s) {
  while (s.len > 0 &&
         (s.data[0] == ' ' || s.data[0] == '\t' || s.data[0] == '\r')) {
    s.data++;
    s.len--;
  }
  while (s.len > 0 && (s.data[s.len - 1] == ' ' || s.data[s.len - 1] == '\t' ||
                       s.data[s.len - 1] == '\r')) {
    s.len--;
  }
  return s;
}

static bool section_is(Str s, char const* name) {
  return str_equal_fold(s, str_from_cstr(name));
}

static bool key_is(Str s, char const* name) {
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
  *warnings = str_concat(arena, *warnings,
                         str_concat(arena, text, str_from_cstr("\n")));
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

static bool parse_jit(Str value, JitMode* mode) {
  if (str_equal_fold(value, "off")) {
    *mode = JitMode::Off;
    return true;
  }
  if (str_equal_fold(value, "on")) {
    *mode = JitMode::On;
    return true;
  }
  if (str_equal_fold(value, "auto")) {
    *mode = JitMode::Auto;
    return true;
  }
  return false;
}

static bool parse_fastmem(Str value, FastmemMode* mode) {
  if (str_equal_fold(value, "off")) {
    *mode = FastmemMode::Off;
    return true;
  }
  if (str_equal_fold(value, "on")) {
    *mode = FastmemMode::On;
    return true;
  }
  if (str_equal_fold(value, "auto")) {
    *mode = FastmemMode::Auto;
    return true;
  }
  return false;
}

static bool is_hex_digit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

static bool parse_controller_identity(Str value, Str* out) {
  if (value.len == 0) {
    *out = {};
    return true;
  }
  // SDL controller identity: 32 hex GUID digits and an optional colon plus
  // hex-encoded serial bytes. Anything else is a damaged value.
  if (value.len < 32) {
    return false;
  }
  for (iz i = 0; i < 32; i++) {
    if (!is_hex_digit(value.data[i])) {
      return false;
    }
  }
  if (value.len == 32) {
    *out = value;
    return true;
  }
  if (value.data[32] != ':' || value.len < 35 || ((value.len - 33) & 1) != 0) {
    return false;
  }
  for (iz i = 33; i < value.len; i++) {
    if (!is_hex_digit(value.data[i])) {
      return false;
    }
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
  if (section_is(section, "paths")) {
    if (key_is(key, "bios")) {
      options->bios = value;
      return true;
    }
    if (key_is(key, "disc")) {
      options->cd = value;
      return true;
    }
    if (key_is(key, "exe")) {
      options->exe = value;
      return true;
    }
    return true; // unknown key in a known section is ignored
  }

  if (section_is(section, "recent")) {
    u32 index = 0;
    if (!parse_u32_range(key, 0, 7, &index)) {
      return false;
    }
    // The launcher hands these to ImGui, which wants NUL-terminated labels.
    recent->paths[index] = clone_cstr(arena, value);
    if (recent->count < index + 1) {
      recent->count = index + 1;
    }
    return true;
  }

  if (section_is(section, "video")) {
    if (key_is(key, "scale")) {
      // Legacy key: sizes the first window when no geometry is saved yet.
      // No longer written back; window_* below supersedes it.
      return parse_u32_range(value, 0, 8, &options->scale);
    }
    if (key_is(key, "window_x")) {
      return parse_i32_range(value, -16384, 16384, &options->window_x);
    }
    if (key_is(key, "window_y")) {
      return parse_i32_range(value, -16384, 16384, &options->window_y);
    }
    if (key_is(key, "window_width")) {
      if (!parse_u32_range(value, 1, 16384, &options->window_width)) {
        return false;
      }
      options->window_geometry_set = options->window_height > 0;
      return true;
    }
    if (key_is(key, "window_height")) {
      if (!parse_u32_range(value, 1, 16384, &options->window_height)) {
        return false;
      }
      options->window_geometry_set = options->window_width > 0;
      return true;
    }
    if (key_is(key, "fullscreen")) {
      return parse_bool(value, &options->fullscreen);
    }
    if (key_is(key, "vsync")) {
      return parse_bool(value, &options->vsync);
    }
    if (key_is(key, "stats")) {
      return parse_bool(value, &options->stats);
    }
    return true;
  }

  if (section_is(section, "audio")) {
    if (key_is(key, "enabled")) {
      bool enabled = true;
      if (!parse_bool(value, &enabled)) {
        return false;
      }
      options->no_audio = !enabled;
      return true;
    }
    if (key_is(key, "volume")) {
      return parse_u32_range(value, 0, 100, &options->volume);
    }
    return true;
  }

  if (section_is(section, "emulation")) {
    if (key_is(key, "region")) {
      return parse_region(value, &options->region, &options->region_set);
    }
    if (key_is(key, "jit")) {
      return parse_jit(value, &options->jit);
    }
    if (key_is(key, "fastmem")) {
      return parse_fastmem(value, &options->fastmem);
    }
    if (key_is(key, "fast_boot")) {
      return parse_bool(value, &options->fast_boot);
    }
    if (key_is(key, "cache")) {
      bool enabled = true;
      if (!parse_bool(value, &enabled)) {
        return false;
      }
      options->no_cache = !enabled;
      return true;
    }
    return true;
  }

  if (section_is(section, "cards")) {
    if (key_is(key, "card0")) {
      options->card0 = value;
      return true;
    }
    if (key_is(key, "card1")) {
      options->card1 = value;
      return true;
    }
    return true;
  }

  if (section_is(section, "controllers")) {
    if (key_is(key, "port1")) {
      return parse_controller_identity(value, &options->controller[0]);
    }
    if (key_is(key, "port2")) {
      return parse_controller_identity(value, &options->controller[1]);
    }
    if (key_is(key, "rumble")) {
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
  text += std::format("bios = {}\n", options.bios);
  text += std::format("disc = {}\n", options.cd);
  text += std::format("exe = {}\n", options.exe);

  text += "\n[recent]\n";
  for (u32 i = 0; i < recent.count && i < 8; i++) {
    text += std::format("{} = {}\n", i, recent.paths[i]);
  }

  text += "\n[video]\n";
  if (options.window_geometry_set) {
    text += std::format("window_x = {}\n", options.window_x);
    text += std::format("window_y = {}\n", options.window_y);
    text += std::format("window_width = {}\n", options.window_width);
    text += std::format("window_height = {}\n", options.window_height);
  }
  text += std::format("fullscreen = {}\n", options.fullscreen ? 1 : 0);
  text += std::format("vsync = {}\n", options.vsync ? 1 : 0);
  text += std::format("stats = {}\n", options.stats ? 1 : 0);

  text += "\n[audio]\n";
  text += std::format("enabled = {}\n", options.no_audio ? 0 : 1);
  text += std::format("volume = {}\n", options.volume);

  text += "\n[emulation]\n";
  text += std::format("region = {}\n", region_text(options));
  text += std::format("jit = {}\n", jit_text(options.jit));
  text += std::format("fastmem = {}\n", fastmem_text(options.fastmem));
  text += std::format("fast_boot = {}\n", options.fast_boot ? 1 : 0);
  text += std::format("cache = {}\n", options.no_cache ? 0 : 1);

  text += "\n[cards]\n";
  text += std::format("card0 = {}\n", options.card0);
  text += std::format("card1 = {}\n", options.card1);

  text += "\n[controllers]\n";
  text += std::format("port1 = {}\n", options.controller[0]);
  text += std::format("port2 = {}\n", options.controller[1]);
  text += std::format("rumble = {}\n", options.rumble_enabled ? 1 : 0);

  Str temp = str_concat(arena, path, str_from_cstr(".tmp"));
  if (!file_write(temp, (u8 const*)text.data(), (iz)text.size())) {
    if (error) {
      *error = str_from_cstr("could not write the settings file");
    }
    return false;
  }
  if (!os_file_replace(temp, path)) {
    if (error) {
      *error = str_from_cstr("could not replace the settings file");
    }
    return false;
  }
  return true;
}

void settings_recent_add(Arena* arena, RecentMedia* recent, Str path) {
  if (!recent || path.len == 0) {
    return;
  }
  Str stored = clone_cstr(arena, path);

  u32 kept = 0;
  u32 count = recent->count > 8 ? 8 : recent->count;
  for (u32 i = 0; i < count; i++) {
    if (str_equal_fold(recent->paths[i], stored)) {
      continue;
    }
    recent->paths[kept++] = recent->paths[i];
  }
  if (kept == 8) {
    kept = 7;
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
