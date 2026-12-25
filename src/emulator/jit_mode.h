#pragma once

#include "base.h"

// Host-code generation policy. `Auto` enables the JIT when the build and host
// support it; `On` requests it explicitly and reports when it is unavailable.
enum class JitMode : u8 {
  Off,
  On,
  Auto,
};

// Option values are case-insensitive across settings and command lines.
inline bool jit_mode_parse(Str text, JitMode* out) {
  if (str_equal_fold(text, "off")) {
    *out = JitMode::Off;
  } else if (str_equal_fold(text, "on")) {
    *out = JitMode::On;
  } else if (str_equal_fold(text, "auto")) {
    *out = JitMode::Auto;
  } else {
    return false;
  }
  return true;
}

inline char const* jit_mode_name(JitMode mode) {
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
