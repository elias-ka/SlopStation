#include "region.h"

ConsoleRegion region_from_exe(Str exe_data, ConsoleRegion fallback) {
  constexpr iz HEADER_SIZE = 0x800;
  constexpr iz MARKER_OFFSET = 0x4C;
  if (exe_data.len < HEADER_SIZE) {
    return fallback;
  }

  // The documented PS-X EXE marker starts at offset 4Ch with one of these
  // exact case-sensitive strings. ps1_docs/cdr/cdromfileformats/executables.md
  Str marker{exe_data.data + MARKER_OFFSET, HEADER_SIZE - MARKER_OFFSET};
  struct RegionMarker {
    Str prefix;
    ConsoleRegion region;
  };
  static constexpr RegionMarker REGION_MARKERS[] = {
      {"Sony Computer Entertainment Inc. for North America area",
       ConsoleRegion::America},
      {"Sony Computer Entertainment Inc. for Japan area", ConsoleRegion::Japan},
      {"Sony Computer Entertainment Inc. for Europe area",
       ConsoleRegion::Europe},
  };
  for (RegionMarker const& entry : REGION_MARKERS) {
    if (str_starts_with(marker, entry.prefix)) {
      return entry.region;
    }
  }
  return fallback;
}

ConsoleRegion region_from_bios(Str bios_data, ConsoleRegion fallback) {
  // 0xBFC7FF32 in the KSEG1 BIOS window, i.e. file offset 0x7FF32.
  constexpr iz VERSION_OFFSET = 0x7FF32;
  constexpr iz VERSION_WINDOW = 0x40;
  if (bios_data.len <= VERSION_OFFSET) {
    return fallback;
  }

  iz available = bios_data.len - VERSION_OFFSET;
  iz window_len = available < VERSION_WINDOW ? available : VERSION_WINDOW;
  Str window{bios_data.data + VERSION_OFFSET, window_len};
  Str prefix = "System ROM Version ";
  if (!str_starts_with(window, prefix)) {
    return fallback;
  }

  // "3.0 01/06/97 E\0": the region letter is the last non-space byte before
  // the terminator. ps1_docs/kernelbios/versions.md
  Str rest = str_cut_head(window, prefix.len);
  iz end = 0;
  while (end < rest.len && rest.data[end] != '\0') {
    end++;
  }
  rest = str_trim_right(str_take_head(rest, end));
  if (rest.len == 0) {
    return fallback;
  }

  switch (rest.data[rest.len - 1]) {
  case 'A':
    return ConsoleRegion::America;
  case 'E':
    return ConsoleRegion::Europe;
  case 'J':
    return ConsoleRegion::Japan;
  default:
    return fallback;
  }
}

bool console_region_parse(Str text, ConsoleRegion* region, bool* region_set) {
  if (str_equal_fold(text, "auto")) {
    *region_set = false;
    return true;
  }
  if (str_equal_fold(text, "america")) {
    *region = ConsoleRegion::America;
  } else if (str_equal_fold(text, "europe")) {
    *region = ConsoleRegion::Europe;
  } else if (str_equal_fold(text, "japan")) {
    *region = ConsoleRegion::Japan;
  } else {
    return false;
  }
  *region_set = true;
  return true;
}

char const* region_name(ConsoleRegion region) {
  switch (region) {
  case ConsoleRegion::Europe:
    return "Europe";
  case ConsoleRegion::Japan:
    return "Japan";
  default:
    return "America";
  }
}
