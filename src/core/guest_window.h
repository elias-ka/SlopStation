#pragma once

#include "base.h"

// A per-machine guest-address window. `base + guest_offset` is the host address
// of a guest virtual address; the backing object is shared by every view so
// RAM and BIOS aliases observe the same bytes. The platform implementation
// returns null when the host cannot provide an exact 4 KiB mapping, in which
// case the caller keeps the checked bus path.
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
  GUEST_WINDOW_PAGE_SIZE = 4096,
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

// True when the range is covered by records of `count` guest intervals with
// contiguous spans; `is_covered` filters by access level.
template <typename Record, typename Predicate>
static inline bool guest_window_range_covered(iz begin, iz end,
                                              Record const* records, u32 count,
                                              Predicate is_covered) {
  iz cursor = begin;
  while (cursor < end) {
    bool found = false;
    for (u32 i = 0; i < count; i++) {
      Record const& record = records[i];
      iz record_end = (iz)record.guest_offset + record.size;
      if (cursor >= record.guest_offset && cursor < record_end &&
          is_covered(record)) {
        cursor = record_end;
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

static inline bool guest_window_view_allows(GuestWindowAccess access,
                                            bool write) {
  return write ? access == GuestWindowAccess::ReadWrite
               : access != GuestWindowAccess::None;
}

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
  return guest_window_range_covered(
      guest_offset, end, window->views, window->view_count,
      [write](GuestWindowView const& view) {
        return guest_window_view_allows(view.access, write);
      });
}

// True when the range is covered by OS mappings. Protection ranges must stay
// inside the mapped spans; the reservation itself is not addressable.
static inline bool guest_window_is_mapped(GuestWindow const* window,
                                          u32 guest_offset, iz size) {
  if (!window || size <= 0) {
    return false;
  }
  iz end = (iz)guest_offset + size;
  return guest_window_range_covered(
      guest_offset, end, window->maps, window->map_count,
      [](GuestWindowMapping const&) { return true; });
}

// Validation shared by the platform mapping/protection paths.
static inline bool guest_window_map_range_valid(GuestWindow const* window,
                                                iz backing_offset,
                                                u32 guest_offset, iz size,
                                                iz page) {
  if ((backing_offset % page) != 0 || (guest_offset % page) != 0 ||
      (size % page) != 0) {
    return false;
  }
  if ((iz)guest_offset + size > window->size ||
      backing_offset + size > window->backing_size) {
    return false;
  }
  return true;
}

static inline bool guest_window_protect_range_valid(GuestWindow const* window,
                                                    u32 guest_offset, iz size,
                                                    iz page) {
  if ((guest_offset % page) != 0 || (size % page) != 0) {
    return false;
  }
  if ((iz)guest_offset + size > window->size ||
      !guest_window_is_mapped(window, guest_offset, size)) {
    return false;
  }
  return true;
}

static inline void guest_window_add_view(GuestWindow* window, u32 guest_offset,
                                         iz size, GuestWindowAccess access) {
  window->views[window->view_count++] = {guest_offset, size, access};
}

static inline bool guest_window_append_view(GuestWindowView* views,
                                            u32* count,
                                            GuestWindowView view) {
  if (*count >= GUEST_WINDOW_MAX_VIEWS) {
    return false;
  }
  views[(*count)++] = view;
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
      if (!guest_window_append_view(next, &count, view)) {
        return false;
      }
      continue;
    }
    if (view.guest_offset < guest_offset) {
      GuestWindowView head{view.guest_offset,
                           (iz)guest_offset - view.guest_offset, view.access};
      if (!guest_window_append_view(next, &count, head)) {
        return false;
      }
    }
    iz overlap_start =
        view.guest_offset > guest_offset ? view.guest_offset : guest_offset;
    iz overlap_end = view_end < end ? view_end : end;
    GuestWindowView overlap{(u32)overlap_start, overlap_end - overlap_start,
                            access};
    if (!guest_window_append_view(next, &count, overlap)) {
      return false;
    }
    if (view_end > end) {
      GuestWindowView tail{(u32)end, view_end - end, view.access};
      if (!guest_window_append_view(next, &count, tail)) {
        return false;
      }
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
