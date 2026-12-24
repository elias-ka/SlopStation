// Platform-neutral Arena implementation for SlopStation.
//
// The OS layer (reserve/commit/release) is implemented by win32_base.cpp or
// posix_base.cpp; CMake selects exactly one of them.
//
// Derived from skeeto/prospero (UNLICENSE) and EpicGames/raddebugger (MIT).
#include "base.h"

#include <cstdio>
#include <cstdlib>

[[noreturn]] void check_fail(char const* file, int line,
                             char const* expression) {
  std::fprintf(stderr, "%s:%d: check failed: %s\n", file, line, expression);
  std::abort();
}

[[noreturn]] void os_oom() {
  std::fputs("slopstation: out of memory\n", stderr);
  std::abort();
}

bool file_read(Arena* arena, Str path, Str* out) {
  iz mark = arena_pos(arena);
  bool keep = false;
  DEFER({
    if (!keep)
      arena_pop_to(arena, mark);
  });

  char* cpath = str_to_cstr(arena, path);
  std::FILE* file = std::fopen(cpath, "rb");
  if (!file) {
    return false;
  }
  DEFER({ std::fclose(file); });

  if (std::fseek(file, 0, SEEK_END) != 0) {
    return false;
  }
  long size = std::ftell(file);
  if (size < 0 || std::fseek(file, 0, SEEK_SET) != 0) {
    return false;
  }

  u8* data = push_bytes(arena, (iz)size);
  if (size > 0 && std::fread(data, 1, (size_t)size, file) != (size_t)size) {
    return false;
  }

  *out = {(char const*)data, (iz)size};
  keep = true;
  return true;
}

static constexpr iz FILE_PATH_CAPACITY = 1024;

static bool path_to_cstr(Str path, char* out) {
  if (path.len <= 0 || path.len >= FILE_PATH_CAPACITY) {
    return false;
  }
  mem_copy(out, path.data, path.len);
  out[path.len] = 0;
  return true;
}

bool file_exists(Str path) {
  char buffer[FILE_PATH_CAPACITY];
  if (!path_to_cstr(path, buffer)) {
    return false;
  }
  std::FILE* file = std::fopen(buffer, "rb");
  if (!file) {
    return false;
  }
  std::fclose(file);
  return true;
}

bool file_write(Str path, u8 const* data, iz size) {
  if (size < 0) {
    return false;
  }
  char buffer[FILE_PATH_CAPACITY];
  if (!path_to_cstr(path, buffer)) {
    return false;
  }
  std::FILE* file = std::fopen(buffer, "wb");
  if (!file) {
    return false;
  }
  bool ok =
      size == 0 || std::fwrite(data, 1, (size_t)size, file) == (size_t)size;
  if (std::fclose(file) != 0) {
    ok = false;
  }
  return ok;
}

// Commit the part of the payload ending at `upto`. The caller guarantees
// that base + committed is page-aligned.
static bool os_commit(Arena* a, iz upto) {
  if (upto <= a->committed) {
    return true;
  }
  u8* start = a->base + a->committed;
  DCHECK(((uz)start & ((uz)os_page_size() - 1)) == 0);
  return os_commit_range(start, upto - a->committed);
}

static void arena_grow(Arena* a, iz need) {
  DCHECK(a);
  DCHECK(need >= 0);

  iz used = arena_pos(a);
  if (need > a->cap - used) {
    os_oom();
  }

  iz required = used + need;
  iz offset = ARENA_HEADER_OFFSET + required;
  iz target = align_up_to(offset, a->grain) - ARENA_HEADER_OFFSET;
  if (target < a->committed) {
    target = a->committed;
  }
  if (target > a->cap) {
    target = a->cap;
  }
  if (target < required || target == a->committed) {
    os_oom();
  }

  if (!os_commit(a, target)) {
    os_oom();
  }
  a->committed = target;
  a->end = a->base + target;
}

Arena* arena_create(iz reserve, iz commit) {
  iz page = os_page_size();
  CHECK(page > 0 && is_pow2((uz)page));
  CHECK(page >= ARENA_HEADER_OFFSET);

  if (reserve < page * 2) {
    reserve = page * 2;
  }
  reserve = align_up(reserve, page);

  if (commit < page) {
    commit = page;
  }
  commit = align_up(commit, page);

  void* map = os_reserve(reserve);
  if (!map || !os_commit_range(map, page)) {
    if (map) {
      os_release(map, (uz)reserve);
    }
    os_oom();
  }

  Arena* a = arena_detail::start_object<Arena>(map);
  a->map = map;
  a->map_cap = (uz)reserve;
  a->base = (u8*)map + ARENA_HEADER_OFFSET;
  a->beg = a->base;
  a->committed = page - ARENA_HEADER_OFFSET;
  a->end = a->base + a->committed;
  a->cap = reserve - ARENA_HEADER_OFFSET;
  a->grain = commit <= a->cap ? commit : page;
  a->cleanups = nullptr;
  return a;
}

void arena_destroy(Arena* a) {
  if (!a) {
    return;
  }
  while (a->cleanups) {
    ArenaCleanup* cleanup = a->cleanups;
    a->cleanups = cleanup->next;
    cleanup->fn(cleanup->ctx);
  }
  os_release(a->map, a->map_cap);
}

void arena_on_destroy(Arena* a, ArenaCleanupFn fn, void* ctx) {
  DCHECK(a);
  CHECK(fn);
  ArenaCleanup* cleanup = push_struct(a, ArenaCleanup);
  cleanup->fn = fn;
  cleanup->ctx = ctx;
  cleanup->next = a->cleanups;
  a->cleanups = cleanup;
}

void* arena_push(Arena* a, iz size, iz align) {
  DCHECK(a);
  DCHECK(size >= 0);
  DCHECK(size <= a->cap);
  DCHECK(align > 0 && is_pow2((uz)align));

  uz addr = (uz)a->beg;
  uz aligned = (addr + (uz)align - 1) & ~((uz)align - 1);
  iz pad = (iz)(aligned - addr);
  iz need = pad + size;

  if (need > (iz)(a->end - a->beg)) {
    arena_grow(a, need);
  }

  u8* p = a->beg + pad;
  a->beg = p + size;
  return p;
}

void* arena_push_zero(Arena* a, iz size, iz align) {
  void* p = arena_push(a, size, align);
  mem_zero(p, size);
  return p;
}

iz arena_pos(Arena* a) {
  DCHECK(a);
  return (iz)(a->beg - a->base);
}

void arena_pop_to(Arena* a, iz pos) {
  DCHECK(a);
  DCHECK(pos >= 0 && pos <= arena_pos(a));
  a->beg = a->base + pos;
}

void arena_clear(Arena* a) { arena_pop_to(a, 0); }
