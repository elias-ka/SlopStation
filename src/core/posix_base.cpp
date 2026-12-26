// POSIX implementation of the SlopStation OS layer.
#include "base.h"
#include "guest_window.h"

#include <arpa/inet.h>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1
#endif

static constexpr int SOCKET_LISTEN_BACKLOG = 4;

static bool posix_path(Str path, char* out, iz capacity) {
  if (path.len <= 0 || path.len >= capacity) {
    return false;
  }
  mem_copy(out, path.data, path.len);
  out[path.len] = '\0';
  return true;
}

iz os_page_size() {
  static iz page = (iz)sysconf(_SC_PAGESIZE);
  return page;
}

u64 os_time_ns() {
  timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (u64)now.tv_sec * NS_PER_SECOND + (u64)now.tv_nsec;
}

void* os_reserve(iz cap) {
  if (cap <= 0) {
    return nullptr;
  }
  void* p =
      mmap(nullptr, (uz)cap, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? nullptr : p;
}

bool os_commit_range(void* start, iz len) {
  if (len <= 0) {
    return true;
  }
  return mprotect(start, (uz)len, PROT_READ | PROT_WRITE) == 0;
}

void os_release(void* map, uz cap) { munmap(map, cap); }

static u32 g_guest_window_count;

GuestWindow* guest_window_create(Arena* arena, iz reserve_size,
                                 iz backing_size) {
  CHECK(arena);
  if (reserve_size <= 0 || backing_size <= 0) {
    return nullptr;
  }
  if ((iz)os_page_size() != (iz)GUEST_WINDOW_PAGE_SIZE ||
      (backing_size % os_page_size()) != 0) {
    return nullptr;
  }

  void* base = mmap(nullptr, (uz)reserve_size, PROT_NONE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (base == MAP_FAILED) {
    return nullptr;
  }

#if defined(SYS_memfd_create)
  int fd = (int)syscall(SYS_memfd_create, "slopstation-guest", MFD_CLOEXEC);
#else
  int fd = -1;
#endif
  if (fd < 0 || ftruncate(fd, (off_t)backing_size) != 0) {
    if (fd >= 0) {
      close(fd);
    }
    munmap(base, (uz)reserve_size);
    return nullptr;
  }

  GuestWindow* window = push_struct(arena, GuestWindow);
  window->base = (u8*)base;
  window->size = reserve_size;
  window->backing_size = backing_size;
  // Store fd + 1 so a valid descriptor 0 is not mistaken for the null sentinel.
  window->backing = (void*)(intptr_t)(fd + 1);
  g_guest_window_count++;
  return window;
}

u32 guest_window_live_count() { return g_guest_window_count; }

void guest_window_destroy(GuestWindow* window) {
  if (!window) {
    return;
  }
  bool live = window->base != nullptr || window->backing != nullptr;
  if (window->base) {
    munmap(window->base, (uz)window->size);
    window->base = nullptr;
  }
  if (window->backing) {
    close((int)(intptr_t)window->backing - 1);
    window->backing = nullptr;
  }
  window->map_count = 0;
  window->view_count = 0;
  if (live) {
    g_guest_window_count--;
  }
}

bool guest_window_map(GuestWindow* window, iz backing_offset, u32 guest_offset,
                      iz size, bool writable) {
  if (!window || !window->base || !window->backing ||
      window->map_count >= GUEST_WINDOW_MAX_MAPS ||
      window->view_count >= GUEST_WINDOW_MAX_VIEWS) {
    return false;
  }
  iz page = (iz)os_page_size();
  if (!guest_window_map_range_valid(window, backing_offset, guest_offset, size,
                                    page)) {
    return false;
  }

  int fd = (int)(intptr_t)window->backing - 1;
  int prot = writable ? (PROT_READ | PROT_WRITE) : PROT_READ;
  void* result = mmap(window->base + guest_offset, (uz)size, prot,
                      MAP_SHARED | MAP_FIXED, fd, (off_t)backing_offset);
  if (result == MAP_FAILED) {
    return false;
  }
  window->maps[window->map_count++] = {guest_offset, size};
  guest_window_add_view(window, guest_offset, size,
                        writable ? GuestWindowAccess::ReadWrite
                                 : GuestWindowAccess::Read);
  return true;
}

bool guest_window_protect(GuestWindow* window, u32 guest_offset, iz size,
                          GuestWindowAccess access) {
  if (!window || !window->base) {
    return false;
  }
  iz page = (iz)os_page_size();
  if (!guest_window_protect_range_valid(window, guest_offset, size, page)) {
    return false;
  }

  int prot = access == GuestWindowAccess::None   ? PROT_NONE
             : access == GuestWindowAccess::Read ? PROT_READ
                                                 : (PROT_READ | PROT_WRITE);
  if (mprotect(window->base + guest_offset, (uz)size, prot) != 0) {
    return false;
  }
  return guest_window_set_access(window, guest_offset, size, access);
}

bool file_map(Str path, FileMap* out) {
  CHECK(out);
  *out = {};
  char buffer[FILE_PATH_CAPACITY];
  if (!posix_path(path, buffer, FILE_PATH_CAPACITY)) {
    return false;
  }

  int fd = open(buffer, O_RDONLY);
  if (fd < 0) {
    return false;
  }
  bool keep = false;
  DEFER({
    if (!keep)
      close(fd);
  });

  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0) {
    return false;
  }

  void* data = mmap(nullptr, (uz)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (data == MAP_FAILED) {
    return false;
  }
  DEFER({
    if (!keep)
      munmap(data, (uz)st.st_size);
  });

  out->mapping = (void*)(intptr_t)(fd + 1);
  out->data = (u8 const*)data;
  out->size = (uz)st.st_size;
  keep = true;
  return true;
}

void file_unmap(FileMap* map) {
  if (!map) {
    return;
  }
  if (map->data) {
    munmap((void*)map->data, map->size);
  }
  if (map->mapping) {
    close((int)(intptr_t)map->mapping - 1);
  }
  *map = {};
}

bool os_parse_ipv4(Str host, u32* out) {
  if (!out || host.len <= 0 || host.len >= 16) {
    return false;
  }
  char text[16];
  mem_copy(text, host.data, host.len);
  text[host.len] = '\0';
  in_addr address{};
  if (inet_pton(AF_INET, text, &address) != 1) {
    return false;
  }
  *out = (u32)address.s_addr;
  return true;
}

static bool socket_address(char const* host, u16 port, sockaddr_in* out) {
  if (!out) {
    return false;
  }
  Str name = host && host[0] ? str_from_cstr(host) : str_from_cstr("127.0.0.1");
  u32 ipv4 = 0;
  if (!os_parse_ipv4(name, &ipv4)) {
    return false;
  }
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = ipv4;
  *out = address;
  return true;
}

bool os_socket_init() { return true; }

OsSocket os_socket_listen(char const* host, u16 port, u16* bound_port) {
  int listener = socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0) {
    return OS_SOCKET_INVALID;
  }
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#ifdef SO_NOSIGPIPE
  setsockopt(listener, SOL_SOCKET, SO_NOSIGPIPE, &reuse, sizeof(reuse));
#endif

  sockaddr_in address = {};
  if (!socket_address(host, port, &address)) {
    close(listener);
    return OS_SOCKET_INVALID;
  }
  if (bind(listener, (sockaddr const*)&address, sizeof(address)) != 0 ||
      listen(listener, SOCKET_LISTEN_BACKLOG) != 0) {
    close(listener);
    return OS_SOCKET_INVALID;
  }
  sockaddr_in actual = {};
  socklen_t actual_len = sizeof(actual);
  if (getsockname(listener, (sockaddr*)&actual, &actual_len) == 0 &&
      bound_port) {
    *bound_port = ntohs(actual.sin_port);
  }
  return (OsSocket)listener;
}

OsSocket os_socket_connect(char const* host, u16 port) {
  int socket_handle = socket(AF_INET, SOCK_STREAM, 0);
  if (socket_handle < 0) {
    return OS_SOCKET_INVALID;
  }
  sockaddr_in address = {};
  if (!socket_address(host, port, &address)) {
    close(socket_handle);
    return OS_SOCKET_INVALID;
  }
  if (connect(socket_handle, (sockaddr const*)&address, sizeof(address)) != 0) {
    close(socket_handle);
    return OS_SOCKET_INVALID;
  }
  return (OsSocket)socket_handle;
}

static timeval socket_timeout(u32 timeout_ms) {
  timeval timeout = {};
  timeout.tv_sec = (time_t)(timeout_ms / 1000);
  timeout.tv_usec = (suseconds_t)((timeout_ms % 1000) * 1000);
  return timeout;
}

OsSocket os_socket_accept(OsSocket listener, u32 timeout_ms) {
  if (listener == OS_SOCKET_INVALID) {
    return OS_SOCKET_INVALID;
  }
  int fd = (int)listener;
  if (fd < 0 || fd >= FD_SETSIZE) {
    return OS_SOCKET_INVALID;
  }
  fd_set set;
  FD_ZERO(&set);
  FD_SET(fd, &set);
  timeval timeout = socket_timeout(timeout_ms);
  int ready = select(fd + 1, &set, nullptr, nullptr, &timeout);
  if (ready <= 0) {
    return OS_SOCKET_INVALID;
  }
  int client = accept(fd, nullptr, nullptr);
  return client < 0 ? OS_SOCKET_INVALID : (OsSocket)client;
}

bool os_socket_wait_readable(OsSocket socket_handle, u32 timeout_ms) {
  if (socket_handle == OS_SOCKET_INVALID) {
    return false;
  }
  int fd = (int)socket_handle;
  if (fd < 0 || fd >= FD_SETSIZE) {
    return false;
  }
  fd_set set;
  FD_ZERO(&set);
  FD_SET(fd, &set);
  timeval timeout = socket_timeout(timeout_ms);
  return select(fd + 1, &set, nullptr, nullptr, &timeout) > 0;
}

iz os_socket_recv(OsSocket socket_handle, void* data, iz cap) {
  if (socket_handle == OS_SOCKET_INVALID || cap <= 0) {
    return -1;
  }
  ssize_t received = recv((int)socket_handle, data, (size_t)cap, 0);
  return (iz)received;
}

iz os_socket_send(OsSocket socket_handle, void const* data, iz len) {
  if (socket_handle == OS_SOCKET_INVALID || len <= 0) {
    return 0;
  }
  int flags = 0;
#ifdef MSG_NOSIGNAL
  flags = MSG_NOSIGNAL;
#endif
  ssize_t sent = send((int)socket_handle, data, (size_t)len, flags);
  return (iz)sent;
}

void os_socket_close(OsSocket socket_handle) {
  if (socket_handle != OS_SOCKET_INVALID) {
    close((int)socket_handle);
  }
}

// Settings live beside the executable, so the host needs its own directory.
bool os_executable_dir(Arena* arena, Str* out) {
#if defined(__linux__)
  char buffer[FILE_PATH_CAPACITY];
  ssize_t written = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (written <= 0) {
    return false;
  }
  buffer[written] = '\0';
  char* slash = strrchr(buffer, '/');
  if (!slash) {
    return false;
  }
  *slash = '\0';

  iz len = (iz)(slash - buffer);
  char* text = push_array(arena, char, len + 1);
  mem_copy(text, buffer, len + 1);
  out->data = text;
  out->len = len;
  return true;
#else
  (void)arena;
  (void)out;
  return false;
#endif
}

bool os_file_replace(Str from, Str to) {
  char from_text[FILE_PATH_CAPACITY];
  char to_text[FILE_PATH_CAPACITY];
  if (!posix_path(from, from_text, FILE_PATH_CAPACITY) ||
      !posix_path(to, to_text, FILE_PATH_CAPACITY)) {
    return false;
  }
  return std::rename(from_text, to_text) == 0;
}

static bool posix_skip_dir_entry(char const* name) {
  return std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0;
}

static bool posix_regular_file(char const* dir, char const* name) {
  char full[FILE_PATH_CAPACITY];
  int written = std::snprintf(full, sizeof(full), "%s/%s", dir, name);
  if (written <= 0 || written >= (int)sizeof(full)) {
    return false;
  }
  struct stat info;
  return stat(full, &info) == 0 && S_ISREG(info.st_mode);
}

static bool posix_regular_entry(char const* dir, dirent const* entry) {
  return !posix_skip_dir_entry(entry->d_name) &&
         posix_regular_file(dir, entry->d_name);
}

bool os_list_files(Arena* arena, Str directory, Str** out_names,
                   u32* out_count) {
  if (!out_names || !out_count) {
    return false;
  }
  *out_names = nullptr;
  *out_count = 0;
  if (!arena || directory.len <= 0) {
    return false;
  }

  char dir[FILE_PATH_CAPACITY];
  if (!posix_path(directory, dir, FILE_PATH_CAPACITY)) {
    return false;
  }

  DIR* stream = opendir(dir);
  if (!stream) {
    return false;
  }
  u32 count = 0;
  for (;;) {
    dirent* entry = readdir(stream);
    if (!entry) {
      break;
    }
    if (posix_regular_entry(dir, entry)) {
      count++;
    }
  }
  closedir(stream);
  if (count == 0) {
    return true;
  }

  Str* names = push_array(arena, Str, count);
  stream = opendir(dir);
  if (!stream) {
    return false;
  }
  u32 index = 0;
  for (;;) {
    dirent* entry = readdir(stream);
    if (!entry) {
      break;
    }
    if (!posix_regular_entry(dir, entry) || index >= count) {
      continue;
    }
    iz len = (iz)std::strlen(entry->d_name);
    char* text = push_array(arena, char, len);
    mem_copy(text, entry->d_name, len);
    names[index++] = {text, len};
  }
  closedir(stream);
  *out_names = names;
  *out_count = index;
  return true;
}

bool os_file_size(Str path, u64* out) {
  char text[FILE_PATH_CAPACITY];
  if (!out || !posix_path(path, text, FILE_PATH_CAPACITY)) {
    return false;
  }
  struct stat info;
  if (stat(text, &info) != 0 || S_ISDIR(info.st_mode)) {
    return false;
  }
  *out = (u64)info.st_size;
  return true;
}
