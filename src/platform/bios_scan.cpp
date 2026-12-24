#include "bios_scan.h"

#include "bus.h"

static bool bios_file_size_matches(Str path) {
  u64 size = 0;
  return os_file_size(path, &size) && size == (u64)BUS_BIOS_SIZE;
}

static bool bios_name_matches(Arena* arena, Str directory, Str name) {
  ScratchGuard scratch(arena);
  return bios_file_size_matches(str_join(arena, directory, name));
}

static void bios_sort_by_name(BiosFileList* list) {
  for (u32 i = 1; i < list->count; i++) {
    BiosFile key = list->entries[i];
    u32 j = i;
    while (j > 0 && str_compare(list->entries[j - 1].name, key.name) > 0) {
      list->entries[j] = list->entries[j - 1];
      j--;
    }
    list->entries[j] = key;
  }
}

void bios_find_in_directory(Arena* arena, Str directory, BiosFileList* out) {
  if (!out) {
    return;
  }
  *out = {};
  if (!arena || directory.len <= 0) {
    return;
  }

  Str* names = nullptr;
  u32 name_count = 0;
  if (!os_list_files(arena, directory, &names, &name_count)) {
    return;
  }

  u32 matches = 0;
  for (u32 i = 0; i < name_count; i++) {
    if (bios_name_matches(arena, directory, names[i])) {
      matches++;
    }
  }
  if (matches == 0) {
    return;
  }

  BiosFile* entries = push_array(arena, BiosFile, matches);
  u32 found = 0;
  for (u32 i = 0; i < name_count; i++) {
    Str path = str_join(arena, directory, names[i]);
    if (!bios_file_size_matches(path)) {
      continue;
    }
    entries[found++] = {names[i], path};
  }
  out->entries = entries;
  out->count = found;
  bios_sort_by_name(out);
}

void bios_find_beside_executable(Arena* arena, BiosFileList* out) {
  if (!out) {
    return;
  }
  *out = {};
  if (!arena) {
    return;
  }
  Str directory;
  if (!os_executable_dir(arena, &directory)) {
    return;
  }
  bios_find_in_directory(arena, directory, out);
}
