#pragma once

#include "base.h"

#include <charconv>
#include <limits>
#include <system_error>

// Fail-closed numeric option parsing. std::from_chars rejects leading
// whitespace and trailing characters; the explicit sign check keeps unsigned
// options from accepting "+1" or "-1". See the platform/host-cli spec.

namespace parse_detail {

template <typename T>
[[nodiscard]] inline bool parse_decimal(Str text, T* out) {
  if (!out || text.len <= 0) {
    return false;
  }
  T value = 0;
  char const* first = text.data;
  char const* last = text.data + text.len;
  auto [end, ec] = std::from_chars(first, last, value, 10);
  if (ec != std::errc{} || end != last) {
    return false;
  }
  *out = value;
  return true;
}

} // namespace parse_detail

[[nodiscard]] inline bool parse_u64(Str text, u64* out) {
  if (!out || text.len <= 0) {
    return false;
  }
  if (text.data[0] == '+' || text.data[0] == '-') {
    return false;
  }
  return parse_detail::parse_decimal(text, out);
}

[[nodiscard]] inline bool parse_u32(Str text, u32* out) {
  if (!out) {
    return false;
  }
  u64 value = 0;
  if (!parse_u64(text, &value) || value > std::numeric_limits<u32>::max()) {
    return false;
  }
  *out = (u32)value;
  return true;
}

[[nodiscard]] inline bool parse_u32_range(Str text, u32 minimum, u32 maximum,
                                          u32* out) {
  if (!out) {
    return false;
  }
  u32 value = 0;
  if (!parse_u32(text, &value) || value < minimum || value > maximum) {
    return false;
  }
  *out = value;
  return true;
}

[[nodiscard]] inline bool parse_i32_range(Str text, s32 minimum, s32 maximum,
                                          s32* out) {
  if (!out || text.len <= 0 || text.data[0] == '+') {
    return false;
  }
  s32 value = 0;
  if (!parse_detail::parse_decimal(text, &value) || value < minimum ||
      value > maximum) {
    return false;
  }
  *out = value;
  return true;
}
