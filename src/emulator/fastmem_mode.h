#pragma once

#include "mode_option.h"

// Guest-window policy. `Auto` uses the window when the build and host support
// it; `On` requests it explicitly and reports when it is unavailable.
enum class FastmemMode : u8 {
  Off = (u8)ModeOption::Off,
  On = (u8)ModeOption::On,
  Auto = (u8)ModeOption::Auto,
};

// Option values are case-insensitive across settings and command lines.
inline bool fastmem_mode_parse(Str text, FastmemMode* out) {
  u8 value;
  if (!mode_option_parse(text, &value)) {
    return false;
  }
  *out = (FastmemMode)value;
  return true;
}

inline char const* fastmem_mode_name(FastmemMode mode) {
  return mode_option_name((u8)mode);
}
