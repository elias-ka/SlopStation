#pragma once

#include "base.h"

#include <format>
#include <string_view>

// Cold-path formatting support. Keep this out of base.h so the foundation does
// not pull in <format>.
template <>
struct std::formatter<Str, char> : std::formatter<std::string_view, char> {
  template <typename FormatContext>
  auto format(Str s, FormatContext& ctx) const {
    return std::formatter<std::string_view, char>::format(s.view(), ctx);
  }
};
