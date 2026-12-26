#pragma once

#include "mode_option.h"

// Host-code generation policy. `Auto` enables the JIT when the build and host
// support it; `On` requests it explicitly and reports when it is unavailable.
enum class JitMode : u8 {
  Off = (u8)ModeOption::Off,
  On = (u8)ModeOption::On,
  Auto = (u8)ModeOption::Auto,
};

// Option values are case-insensitive across settings and command lines.
inline bool jit_mode_parse(Str text, JitMode* out) {
  u8 value;
  if (!mode_option_parse(text, &value)) {
    return false;
  }
  *out = (JitMode)value;
  return true;
}

inline char const* jit_mode_name(JitMode mode) {
  return mode_option_name((u8)mode);
}
