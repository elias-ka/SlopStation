#include "bios_scan.h"

#include "bus.h"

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
  CHECK(arena);
  CHECK(out);
  *out = {};
  if (directory.len <= 0) {
    return;
  }

  Str* names = nullptr;
  u32 name_count = 0;
  if (!os_list_files(arena, directory, &names, &name_count)) {
    return;
  }

  u32 matches = 0;
  {
    ScratchGuard scratch(arena);
    Arena* scratch_arena = scratch.scratch.arena;
    Str* paths = push_array(scratch_arena, Str, name_count);
    for (u32 i = 0; i < name_count; i++) {
      paths[i] = str_join(scratch_arena, directory, names[i]);
      u64 size = 0;
      if (os_file_size(paths[i], &size) && size == (u64)BUS_BIOS_SIZE) {
        names[matches] = names[i];
        paths[matches] = paths[i];
        matches++;
      }
    }
    if (matches == 0) {
      return;
    }

    BiosFile* entries = push_array(arena, BiosFile, matches);
    for (u32 i = 0; i < matches; i++) {
      entries[i] = {names[i], str_clone(arena, paths[i])};
    }
    out->entries = entries;
    out->count = matches;
  }
  bios_sort_by_name(out);
}

void bios_find_beside_executable(Arena* arena, BiosFileList* out) {
  CHECK(arena);
  CHECK(out);
  *out = {};
  Str directory;
  if (!os_executable_dir(arena, &directory)) {
    return;
  }
  bios_find_in_directory(arena, directory, out);
}
