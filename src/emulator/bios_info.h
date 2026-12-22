#pragma once

#include "base.h"
#include "region.h"

enum class BiosFastBootType : u8 {
  None = 0,
  Type1 = 1,
};

struct KnownBios {
  char const* description;
  char const* version;
  ConsoleRegion region;
  bool region_check;
  BiosFastBootType fast_boot;
  char const* md5;
};

// Identifies a 512 KiB PS1 BIOS image by MD5 against the built-in known BIOS
// table. Returns nullptr for an unknown hash or a differently sized image.
// PS2/PS3 BIOS sizes are out of scope.
KnownBios const* bios_identify(u8 const* image, iz size);

// Returns the built-in known 512 KiB PS1 BIOS entries and their count.
KnownBios const* bios_known_table(u32* count);
