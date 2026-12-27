// Foundation for SlopStation: types, memory arenas, and strings.
//
// Arena design is derived from skeeto/prospero (UNLICENSE) and
// EpicGames/raddebugger (MIT). This file does not pull in any platform headers;
// the OS layer lives in win32_base.cpp / posix_base.cpp.
#pragma once

#if !defined(_M_X64) && !defined(__x86_64__)
#error "SlopStation targets x86-64 only"
#endif

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

using s8 = std::int8_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

using f32 = float;
using f64 = double;

using iz = std::ptrdiff_t; // signed index, pointer difference
using uz = std::size_t;    // unsigned size

// The emulator stores guest words in host layout; x86-64 is little-endian,
// matching the PS1, so the byte helpers below can copy directly.
static_assert(std::endian::native == std::endian::little,
              "SlopStation requires a little-endian host");
static_assert(sizeof(void*) == 8, "SlopStation requires 64-bit x86");

// Force inlining for hot per-instruction helpers. MSVC and GCC/Clang spell it
// differently; keep the attribute in one place.
#if defined(_MSC_VER)
#define SLOP_FORCEINLINE __forceinline
#else
#define SLOP_FORCEINLINE inline __attribute__((always_inline))
#endif

// Diagnostics
//
// CHECK    always enabled.
// DCHECK   debug-only (compiled out under NDEBUG).
// NOTREACHED marks a path that must never execute.
//
// These are intentionally simpler than Google's: no streaming and no
// message expressions. Failure prints file, line, and condition, then aborts.

[[noreturn]] void check_fail(char const* file, int line,
                             char const* expression);

#define CHECK(condition)                                                       \
  ((condition) ? (void)0 : check_fail(__FILE__, __LINE__, #condition))

#if defined(NDEBUG)
#define DCHECK(condition) ((void)0)
#else
#define DCHECK(condition) CHECK(condition)
#endif

#define NOTREACHED() check_fail(__FILE__, __LINE__, "NOTREACHED")

// Memory helpers

inline void mem_copy(void* dst, void const* src, iz len) {
  DCHECK(len >= 0);
  if (len) {
    std::memcpy(dst, src, (uz)len);
  }
}

inline void mem_move(void* dst, void const* src, iz len) {
  DCHECK(len >= 0);
  if (len) {
    std::memmove(dst, src, (uz)len);
  }
}

inline void mem_set(void* dst, u8 value, iz len) {
  DCHECK(len >= 0);
  if (len) {
    std::memset(dst, value, (uz)len);
  }
}

inline void mem_zero(void* dst, iz len) { mem_set(dst, 0, len); }

inline u16 read_u16le(void const* p) {
  u16 value;
  mem_copy(&value, p, (iz)sizeof(value));
  return value;
}

inline u32 read_u32le(void const* p) {
  u32 value;
  mem_copy(&value, p, (iz)sizeof(value));
  return value;
}

inline void write_u16le(void* p, u16 value) {
  mem_copy(p, &value, (iz)sizeof(value));
}

inline void write_u32le(void* p, u32 value) {
  mem_copy(p, &value, (iz)sizeof(value));
}

constexpr bool is_pow2(uz x) { return x != 0 && (x & (x - 1)) == 0; }

constexpr iz align_up(iz value, iz align) {
  DCHECK(value >= 0);
  DCHECK(align > 0 && is_pow2((uz)align));
  return (iz)(((uz)value + (uz)align - 1) & ~((uz)align - 1));
}

constexpr iz align_down(iz value, iz align) {
  DCHECK(value >= 0);
  DCHECK(align > 0 && is_pow2((uz)align));
  return (iz)((uz)value & ~((uz)align - 1));
}

// Round up to any positive alignment, not just powers of two.
constexpr iz align_up_to(iz value, iz align) {
  DCHECK(value >= 0);
  DCHECK(align > 0);
  iz remainder = value % align;
  return remainder ? value + (align - remainder) : value;
}

// Byte-lane mask for a little-endian register access of `width` bytes.
constexpr u32 width_mask(u32 width) {
  DCHECK(width == 1 || width == 2 || width == 4);
  switch (width) {
  case 1:
    return 0xFFu;
  case 2:
    return 0xFFFFu;
  default:
    return 0xFFFFFFFFu;
  }
}

// OS layer. Implemented once per platform in win32_base.cpp or
// posix_base.cpp (CMake selects exactly one).

iz os_page_size();
void* os_reserve(iz cap);
bool os_commit_range(void* start, iz len);
void os_release(void* map, uz cap);
[[noreturn]] void os_oom();

// Monotonic host time in nanoseconds. Used by diagnostics and benchmarks;
// never on a hot path.
u64 os_time_ns();
inline constexpr u64 NS_PER_SECOND = 1'000'000'000ull;

// Minimal TCP socket layer for the debug server. Handles are opaque; the
// platform TUs own the OS headers and error mapping.
using OsSocket = intptr_t;
inline constexpr OsSocket OS_SOCKET_INVALID = (OsSocket)-1;

bool os_socket_init();
OsSocket os_socket_listen(char const* host, u16 port, u16* bound_port);
OsSocket os_socket_connect(char const* host, u16 port);
OsSocket os_socket_accept(OsSocket listener, u32 timeout_ms);
bool os_socket_wait_readable(OsSocket socket, u32 timeout_ms);
iz os_socket_recv(OsSocket socket, void* data, iz cap);
iz os_socket_send(OsSocket socket, void const* data, iz len);
void os_socket_close(OsSocket socket);

// Arenas
//
// An Arena owns one reserved address range. The Arena header lives at the
// start of that reservation, so creating one performs no heap allocation.
// Pages are committed on demand in grains (64 KiB by default).
//
// Lifetime:
//   Arena *a = arena_create(64 << 20);
//   ...
//   arena_destroy(a);
//
// Arenas are not thread-safe. Use one arena per thread, or external
// synchronization.

inline constexpr iz ARENA_HEADER_OFFSET = 128;
inline constexpr iz ARENA_DEFAULT_COMMIT = 64 << 10;
inline constexpr iz FILE_PATH_CAPACITY = 4096;

using ArenaCleanupFn = void (*)(void* ctx);

struct ArenaCleanup {
  ArenaCleanupFn fn;
  void* ctx;
  ArenaCleanup* next;
};

struct Arena {
  void* map;              // reservation base, for release
  uz map_cap;             // full reservation size
  u8* base;               // first allocatable byte (map + ARENA_HEADER_OFFSET)
  u8* beg;                // next allocation
  u8* end;                // end of committed space
  iz cap;                 // reserved payload bytes
  iz committed;           // committed payload bytes
  iz grain;               // commit granularity
  ArenaCleanup* cleanups; // run in reverse registration order by arena_destroy
};

static_assert(sizeof(Arena) <= (uz)ARENA_HEADER_OFFSET,
              "Arena header must fit in the reservation header area");

Arena* arena_create(iz reserve, iz commit = ARENA_DEFAULT_COMMIT);
void arena_destroy(Arena* a);

// Registers a cleanup that runs before the reservation is released. Used by
// machines to release the guest window even when a test only destroys its
// arena.
void arena_on_destroy(Arena* a, ArenaCleanupFn fn, void* ctx);

void* arena_push(Arena* a, iz size, iz align = 8);
void* arena_push_zero(Arena* a, iz size, iz align = 8);

iz arena_pos(Arena* a);
void arena_pop_to(Arena* a, iz pos);
void arena_clear(Arena* a);

// Convenience macros. These only use sizeof/alignof at the call site, so
// they instantiate nothing.
//
// The macros start object lifetimes explicitly: a custom allocator returning
// void* is not one of the standard operations that implicitly create objects.
// P2590 is the C++23 answer, but libstdc++ only got it in GCC 16 (GCC bug
// 117982), so the Linux build falls back to the pre-C++23 idiom below.
namespace arena_detail {

#if defined(__cpp_lib_start_lifetime_as) &&                                    \
    __cpp_lib_start_lifetime_as >= 202207L
template <class T>
inline T* start_array(void* p, iz n) {
  if (n <= 0) {
    return (T*)p;
  }
  return std::start_lifetime_as_array<T>((T*)p, (uz)n);
}

template <class T>
inline T* start_object(void* p) {
  return std::start_lifetime_as<T>((T*)p);
}
#else
// The arenas only hold implicit-lifetime types, and the returned address is
// unchanged, so this is the pre-P2590 spelling of the same operation.
template <class T>
inline T* start_array(void* p, iz) {
  return (T*)p;
}

template <class T>
inline T* start_object(void* p) {
  return (T*)p;
}
#endif

} // namespace arena_detail

#define push_array(a, T, n)                                                    \
  (::arena_detail::start_array<T>(                                             \
      arena_push_zero((a), (iz)sizeof(T) * (iz)(n), (iz)alignof(T)), (iz)(n)))
#define push_array_no_zero(a, T, n)                                            \
  (::arena_detail::start_array<T>(                                             \
      arena_push((a), (iz)sizeof(T) * (iz)(n), (iz)alignof(T)), (iz)(n)))
#define push_struct(a, T)                                                      \
  (::arena_detail::start_object<T>(                                            \
      arena_push_zero((a), (iz)sizeof(T), (iz)alignof(T))))
#define push_bytes(a, n) ((u8*)arena_push((a), (iz)(n), 1))

#define countof(a) (iz)(sizeof(a) / sizeof(*(a)))

// Scratch scopes

struct Scratch {
  Arena* arena;
  iz pos;
};

static inline Scratch scratch_begin(Arena* a) { return {a, arena_pos(a)}; }

static inline void scratch_end(Scratch scratch) {
  arena_pop_to(scratch.arena, scratch.pos);
}

// RAII wrapper for temporary allocations. Non-copyable and non-movable so
// it cannot escape the scope it was created in. Guards must unwind LIFO and
// must not outlive their arena.
struct ScratchGuard {
  Scratch scratch;

  explicit ScratchGuard(Arena* a) : scratch{scratch_begin(a)} {}
  ~ScratchGuard() { scratch_end(scratch); }

  ScratchGuard(ScratchGuard const&) = delete;
  ScratchGuard& operator=(ScratchGuard const&) = delete;
  ScratchGuard(ScratchGuard&&) = delete;
  ScratchGuard& operator=(ScratchGuard&&) = delete;
};

// Scope-exit cleanup for non-arena resources (files, OS handles, SDL objects).
// Non-copyable and non-movable so the body cannot run twice or at the wrong
// time. The DEFER body runs on normal return and on an early return; it must
// not contain return/break/continue. Declare the guard after the objects it
// uses, always pass a braced block as `DEFER({ ... });`, and do not put two
// guards on the same source line.
namespace defer_detail {

template <class F>
struct ScopedDefer {
  explicit ScopedDefer(F callable) : fn{callable} {}
  ScopedDefer(ScopedDefer const&) = delete;
  ScopedDefer& operator=(ScopedDefer const&) = delete;
  ScopedDefer(ScopedDefer&&) = delete;
  ScopedDefer& operator=(ScopedDefer&&) = delete;
  ~ScopedDefer() { fn(); }

  F fn;
};

} // namespace defer_detail

#define SLOP_DEFER_CAT_(a, b) a##b
#define SLOP_DEFER_CAT(a, b) SLOP_DEFER_CAT_(a, b)

#define DEFER(...)                                                             \
  [[maybe_unused]] const auto SLOP_DEFER_CAT(defer_, __LINE__) =               \
      ::defer_detail::ScopedDefer {                                            \
    [&]() __VA_ARGS__                                                          \
  }

// Strings
//
// Str is a non-owning view. It does not allocate and does not null-terminate.
// Use str_clone/str_concat when the bytes need to live in an arena.

struct Str {
  char const* data = nullptr;
  iz len = 0;

  constexpr Str() = default;
  constexpr Str(char const* data, iz len) : data{data}, len{len} {}

  template <iz N>
  constexpr Str(char const (&s)[N]) : data{s}, len{N - 1} {}

  constexpr char operator[](iz i) const {
    DCHECK(i >= 0 && i < len);
    return data[i];
  }

  bool operator==(Str s) const {
    return len == s.len &&
           (len == 0 || std::memcmp(data, s.data, (uz)len) == 0);
  }

  bool operator!=(Str s) const { return !(*this == s); }

  constexpr std::string_view view() const {
    return {data ? data : "", (uz)len};
  }

  operator std::string_view() const { return view(); }
};

// Parses a dotted-quad IPv4 host into network-order `out`. Fails closed on any
// other spelling so an invalid host is never silently replaced by loopback.
bool os_parse_ipv4(Str host, u32* out);

struct Cut {
  Str head;
  Str tail;
  bool ok;
};

inline Str str_from_cstr(char const* s) {
  if (!s) {
    return {};
  }
  return {s, (iz)std::strlen(s)};
}

constexpr Str str_take_head(Str s, iz n) {
  DCHECK(n >= 0 && n <= s.len);
  s.len = n;
  return s;
}

constexpr Str str_cut_head(Str s, iz n) {
  DCHECK(n >= 0 && n <= s.len);
  if (n) {
    s.data += n;
    s.len -= n;
  }
  return s;
}

constexpr Str str_take_tail(Str s, iz n) { return str_cut_head(s, s.len - n); }

constexpr bool str_is_empty(Str s) { return s.len == 0; }

inline s32 str_compare(Str a, Str b) {
  iz len = a.len < b.len ? a.len : b.len;
  if (len) {
    int result = std::memcmp(a.data, b.data, (uz)len);
    if (result) {
      return (s32)result;
    }
  }
  return a.len < b.len ? -1 : a.len > b.len;
}

constexpr u8 ascii_lower(u8 c) {
  return c >= 'A' && c <= 'Z' ? (u8)(c + ('a' - 'A')) : c;
}

constexpr bool str_equal_fold(Str a, Str b) {
  if (a.len != b.len) {
    return false;
  }
  for (iz i = 0; i < a.len; i++) {
    if (ascii_lower((u8)a[i]) != ascii_lower((u8)b[i])) {
      return false;
    }
  }
  return true;
}

inline bool str_starts_with(Str s, Str prefix) {
  return s.len >= prefix.len && str_take_head(s, prefix.len) == prefix;
}

inline bool str_ends_with(Str s, Str suffix) {
  return s.len >= suffix.len && str_take_tail(s, suffix.len) == suffix;
}

inline iz str_find(Str s, Str needle) {
  if (!needle.len) {
    return 0;
  }
  if (needle.len > s.len) {
    return -1;
  }
  iz last = s.len - needle.len;
  for (iz i = 0; i <= last; i++) {
    if (s.data[i] == needle.data[0] &&
        !std::memcmp(s.data + i, needle.data, (uz)needle.len)) {
      return i;
    }
  }
  return -1;
}

inline bool str_contains(Str s, Str needle) { return str_find(s, needle) >= 0; }

constexpr Cut str_cut(Str s, u8 c) {
  iz i = 0;
  for (; i < s.len && (u8)s[i] != c; i++) {
  }
  Cut r = {};
  r.ok = i < s.len;
  r.head = str_take_head(s, i);
  r.tail = str_cut_head(s, i + (r.ok ? 1 : 0));
  return r;
}

constexpr bool str_is_space(u8 c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
         c == '\v';
}

constexpr Str str_trim_left(Str s) {
  for (; s.len && str_is_space((u8)s.data[0]); s.data++, s.len--) {
  }
  return s;
}

constexpr Str str_trim_right(Str s) {
  for (; s.len && str_is_space((u8)s.data[s.len - 1]); s.len--) {
  }
  return s;
}

constexpr Str str_trim(Str s) { return str_trim_left(str_trim_right(s)); }

inline Str str_clone(Arena* a, Str s) {
  if (!s.len) {
    return {};
  }
  char* data = (char*)push_bytes(a, s.len);
  mem_copy(data, s.data, s.len);
  return {data, s.len};
}

inline Str str_concat(Arena* a, Str head, Str tail) {
  iz len = head.len + tail.len;
  if (!len) {
    return {};
  }
  char* data = (char*)push_bytes(a, len);
  mem_copy(data, head.data, head.len);
  mem_copy(data + head.len, tail.data, tail.len);
  return {data, len};
}

inline Str str_join(Arena* a, Str dir, Str name) {
  if (!name.len) {
    return dir;
  }
  if (!dir.len || dir == ".") {
    return name;
  }
  iz len = dir.len + 1 + name.len;
  char* data = (char*)push_bytes(a, len);
  mem_copy(data, dir.data, dir.len);
  data[dir.len] = '/';
  mem_copy(data + dir.len + 1, name.data, name.len);
  return {data, len};
}

// File stem: the last path component without its final extension.
constexpr Str path_stem(Str path) {
  if (path.len <= 0) {
    return {};
  }
  iz start = 0;
  for (iz i = 0; i < path.len; i++) {
    if (path.data[i] == '/' || path.data[i] == '\\') {
      start = i + 1;
    }
  }
  Str name = str_cut_head(path, start);
  iz dot = -1;
  for (iz i = 0; i < name.len; i++) {
    if (name.data[i] == '.') {
      dot = i;
    }
  }
  return dot >= 0 ? str_take_head(name, dot) : name;
}

inline char* str_to_cstr(Arena* a, Str s) {
  char* cstr = (char*)arena_push(a, s.len + 1, 1);
  mem_copy(cstr, s.data, s.len);
  cstr[s.len] = 0;
  return cstr;
}

// File helpers. Cold paths: they allocate from the provided arena and use
// stdio, so keep them out of hot emulator code.

[[nodiscard]] bool file_read(Arena* arena, Str path, Str* out);
[[nodiscard]] bool file_write(Str path, u8 const* data, iz size);
[[nodiscard]] bool file_exists(Str path);

// Directory that contains this executable, cloned into `arena`. Used for the
// settings file that lives beside the binary.
[[nodiscard]] bool os_executable_dir(Arena* arena, Str* out);

// Moves `from` over `to` in one step, creating `to` when it does not exist.
// Used for atomic settings writes.
[[nodiscard]] bool os_file_replace(Str from, Str to);

// Size of a file in bytes.
[[nodiscard]] bool os_file_size(Str path, u64* out);

// Lists regular files directly inside `directory` as bare UTF-8 names.
// The name array and name bytes live in `arena`; `.`, `..`, and
// subdirectories are skipped. Returns false when the directory cannot be
// opened.
[[nodiscard]] bool os_list_files(Arena* arena, Str directory, Str** out_names,
                                 u32* out_count);

// Read-only file mapping for large media such as disc images. The mapping is
// not arena memory and must be released with file_unmap.
struct FileMap {
  void* mapping = nullptr;
  void* file = nullptr;
  u8 const* data = nullptr;
  uz size = 0;
};

[[nodiscard]] bool file_map(Str path, FileMap* out);
void file_unmap(FileMap* map);
