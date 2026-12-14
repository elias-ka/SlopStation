#pragma once

#include "base.h"

// A per-machine fastmem window. `base + window_offset` is the host address of
// a physical RAM or BIOS span; the backing object is shared by every view so
// mirrors observe the same bytes. The JIT translates guest segment aliases to
// this physical layout. The platform implementation returns null when the host
// cannot provide an exact 4 KiB mapping, in which case the caller keeps the
// checked bus path.
enum class GuestWindowAccess : u8 {
  None,
  Read,
  ReadWrite,
};

struct GuestWindowView {
  u32 guest_offset;
  iz size;
  GuestWindowAccess access;
};

struct GuestWindowMapping {
  u32 guest_offset;
  iz size;
};

enum : u32 {
  GUEST_WINDOW_MAX_VIEWS = 96,
  GUEST_WINDOW_MAX_MAPS = 96,
};

struct GuestWindow {
  u8* base;
  iz size;
  iz backing_size;
  void* backing; // section handle (Win32) or file descriptor (POSIX)
  u32 map_count;
  GuestWindowMapping maps[GUEST_WINDOW_MAX_MAPS];
  u32 view_count;
  GuestWindowView views[GUEST_WINDOW_MAX_VIEWS];
};

GuestWindow* guest_window_create(Arena* arena, iz reserve_size,
                                 iz backing_size);
void guest_window_destroy(GuestWindow* window);

// Number of live windows in this process. Used by the machine lifetime test.
u32 guest_window_live_count();

// Maps `size` bytes of the backing object at `backing_offset` to
// `base + guest_offset`. Offsets and sizes are page-aligned.
bool guest_window_map(GuestWindow* window, iz backing_offset, u32 guest_offset,
                      iz size, bool writable);

// Changes the protection of an already mapped view and records the new access
// level. Guest ranges outside the current mirror stay mapped but unreadable, so
// a stale alias faults instead of exposing bytes.
bool guest_window_protect(GuestWindow* window, u32 guest_offset, iz size,
                          GuestWindowAccess access);

// True when every byte of the guest range is mapped with at least `write ?
// ReadWrite : Read` access. Gaps are guards in the reservation.
// ps1_docs/system/memorymap.md
static inline bool guest_window_contains(GuestWindow const* window,
                                         u32 guest_offset, iz size,
                                         bool write = false) {
  if (!window || size <= 0) {
    return false;
  }
  iz end = (iz)guest_offset + size;
  if (end > window->size) {
    return false;
  }
  iz cursor = guest_offset;
  while (cursor < end) {
    bool found = false;
    for (u32 i = 0; i < window->view_count; i++) {
      GuestWindowView const& view = window->views[i];
      iz view_end = (iz)view.guest_offset + view.size;
      bool readable = view.access != GuestWindowAccess::None;
      bool accessible =
          write ? view.access == GuestWindowAccess::ReadWrite : readable;
      if (cursor >= view.guest_offset && cursor < view_end && accessible) {
        cursor = view_end;
        found = true;
        break;
      }
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

// True when the range is covered by OS mappings. Protection ranges must stay
// inside the mapped spans; the reservation itself is not addressable.
static inline bool guest_window_is_mapped(GuestWindow const* window,
                                          u32 guest_offset, iz size) {
  if (!window || size <= 0) {
    return false;
  }
  iz end = (iz)guest_offset + size;
  iz cursor = guest_offset;
  while (cursor < end) {
    bool found = false;
    for (u32 i = 0; i < window->map_count; i++) {
      GuestWindowMapping const& map = window->maps[i];
      iz map_end = (iz)map.guest_offset + map.size;
      if (cursor >= map.guest_offset && cursor < map_end) {
        cursor = map_end;
        found = true;
        break;
      }
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

// Replaces the recorded access intervals with their intersection with the
// requested range, assigning `access` to the covered part. Mapping records are
// untouched, so splitting an interval never splits the OS view.
static inline bool guest_window_set_access(GuestWindow* window,
                                           u32 guest_offset, iz size,
                                           GuestWindowAccess access) {
  GuestWindowView next[GUEST_WINDOW_MAX_VIEWS];
  u32 count = 0;
  iz end = (iz)guest_offset + size;
  for (u32 i = 0; i < window->view_count; i++) {
    GuestWindowView const& view = window->views[i];
    iz view_end = (iz)view.guest_offset + view.size;
    if (view_end <= guest_offset || view.guest_offset >= end) {
      if (count >= GUEST_WINDOW_MAX_VIEWS) {
        return false;
      }
      next[count++] = view;
      continue;
    }
    if (view.guest_offset < guest_offset) {
      if (count >= GUEST_WINDOW_MAX_VIEWS) {
        return false;
      }
      next[count++] = {view.guest_offset, (iz)guest_offset - view.guest_offset,
                       view.access};
    }
    iz overlap_start =
        view.guest_offset > guest_offset ? view.guest_offset : guest_offset;
    iz overlap_end = view_end < end ? view_end : end;
    if (count >= GUEST_WINDOW_MAX_VIEWS) {
      return false;
    }
    next[count++] = {(u32)overlap_start, overlap_end - overlap_start, access};
    if (view_end > end) {
      if (count >= GUEST_WINDOW_MAX_VIEWS) {
        return false;
      }
      next[count++] = {(u32)end, view_end - end, view.access};
    }
  }

  // Adjacent intervals with the same access need only one record.
  u32 merged = 0;
  for (u32 i = 0; i < count; i++) {
    GuestWindowView const& view = next[i];
    if (merged > 0) {
      GuestWindowView& previous = next[merged - 1];
      if ((iz)previous.guest_offset + previous.size == (iz)view.guest_offset &&
          previous.access == view.access) {
        previous.size += view.size;
        continue;
      }
    }
    next[merged++] = view;
  }
  mem_copy(window->views, next, (iz)sizeof(GuestWindowView) * merged);
  window->view_count = merged;
  return true;
}
