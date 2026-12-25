#pragma once

#include "base.h"

// Guest-window policy. `Auto` uses the window when the build and host support
// it; `On` requests it explicitly and reports when it is unavailable.
enum class FastmemMode : u8 {
  Off,
  On,
  Auto,
};

// Option values are case-insensitive across settings and command lines.
inline bool fastmem_mode_parse(Str text, FastmemMode* out) {
  if (str_equal_fold(text, "off")) {
    *out = FastmemMode::Off;
  } else if (str_equal_fold(text, "on")) {
    *out = FastmemMode::On;
  } else if (str_equal_fold(text, "auto")) {
    *out = FastmemMode::Auto;
  } else {
    return false;
  }
  return true;
}

inline char const* fastmem_mode_name(FastmemMode mode) {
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
