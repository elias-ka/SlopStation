#pragma once

#include "base.h"

struct BiosFile {
  Str name;
  Str path;
};

struct BiosFileList {
  BiosFile* entries = nullptr;
  u32 count = 0;
};

// Finds regular files directly inside `directory` whose size equals the
// supported 512 KiB PS1 BIOS size. Entries are sorted by file name; the array,
// names, and full paths live in `arena`. `out` is cleared when nothing matches
// or the directory cannot be read.
void bios_find_in_directory(Arena* arena, Str directory, BiosFileList* out);

// Scans the directory containing this executable for BIOS images.
void bios_find_beside_executable(Arena* arena, BiosFileList* out);
