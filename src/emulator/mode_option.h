#pragma once

#include "base.h"

// Shared off/on/auto policy options: the same ordered names drive both the
// case-insensitive parser and the display name for guest-window and JIT modes.
enum class ModeOption : u8 {
  Off,
  On,
  Auto,
};

inline constexpr Str MODE_OPTION_NAMES[] = {"off", "on", "auto"};

inline bool mode_option_parse(Str text, u8* out) {
  for (u8 i = 0; i < (u8)countof(MODE_OPTION_NAMES); i++) {
    if (str_equal_fold(text, MODE_OPTION_NAMES[i])) {
      *out = i;
      return true;
    }
  }
  return false;
}

inline char const* mode_option_name(u8 value) {
  DCHECK(value < (u8)countof(MODE_OPTION_NAMES));
  return MODE_OPTION_NAMES[value].data;
}
