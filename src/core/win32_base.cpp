// Win32 implementation of the SlopStation OS layer.
#include "base.h"
#include "guest_window.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cwchar>

static constexpr iz WIN32_ALLOC_GRANULARITY = 64 * 1024;
static constexpr int SOCKET_LISTEN_BACKLOG = 4;

iz os_page_size() {
  static iz page = []() -> iz {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return (iz)info.dwPageSize;
  }();
  return page;
}

u64 os_time_ns() {
  static u64 frequency = []() -> u64 {
    LARGE_INTEGER value;
    QueryPerformanceFrequency(&value);
    return (u64)value.QuadPart;
  }();
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  u64 ticks = (u64)counter.QuadPart;
  return ticks / frequency * NS_PER_SECOND +
         ticks % frequency * NS_PER_SECOND / frequency;
}

void* os_reserve(iz cap) {
  if (cap <= 0) {
    return nullptr;
  }
  return VirtualAlloc(nullptr, (SIZE_T)cap, MEM_RESERVE, PAGE_NOACCESS);
}

bool os_commit_range(void* start, iz len) {
  if (len <= 0) {
    return true;
  }
  return VirtualAlloc(start, (SIZE_T)len, MEM_COMMIT, PAGE_READWRITE) !=
         nullptr;
}

void os_release(void* map, uz) { VirtualFree(map, 0, MEM_RELEASE); }

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

using VirtualAlloc2Fn = void*(WINAPI*)(void*, void*, uz, u32, u32, void*, u32);
using MapViewOfFile3Fn = void*(WINAPI*)(void*, void*, void*, u64, uz, u32, u32,
                                        void*, u32);
using UnmapViewOfFileExFn = BOOL(WINAPI*)(void*, u32);

static VirtualAlloc2Fn g_virtual_alloc2;
static MapViewOfFile3Fn g_map_view3;
static UnmapViewOfFileExFn g_unmap_view_ex;
static u32 g_guest_window_count;

static bool guest_window_load_api() {
  // KernelBase exports the placeholder APIs; Kernel32 does not. Both DLLs are
  // present on Windows 10, so prefer KernelBase and keep Kernel32 as a
  // harmless fallback for older layouts.
  HMODULE kernel = GetModuleHandleW(L"KernelBase.dll");
  if (!kernel) {
    kernel = GetModuleHandleW(L"kernel32.dll");
  }
  if (!kernel) {
    return false;
  }
#pragma warning(push)
#pragma warning(disable : 4191)
  g_virtual_alloc2 = (VirtualAlloc2Fn)GetProcAddress(kernel, "VirtualAlloc2");
  g_map_view3 = (MapViewOfFile3Fn)GetProcAddress(kernel, "MapViewOfFile3");
  HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
  if (kernel32 != nullptr) {
    g_unmap_view_ex =
        (UnmapViewOfFileExFn)GetProcAddress(kernel32, "UnmapViewOfFileEx");
  }
  if (g_unmap_view_ex == nullptr) {
    g_unmap_view_ex =
        (UnmapViewOfFileExFn)GetProcAddress(kernel, "UnmapViewOfFileEx");
  }
#pragma warning(pop)
  // UnmapViewOfFileEx is required so destroy can restore placeholders and
  // release every fragment of the reservation; without it the window
  // would leak address space on teardown.
  return g_virtual_alloc2 != nullptr && g_map_view3 != nullptr &&
         g_unmap_view_ex != nullptr;
}

GuestWindow* guest_window_create(Arena* arena, iz reserve_size,
                                 iz backing_size) {
  CHECK(arena);
  if (reserve_size <= 0 || backing_size <= 0) {
    return nullptr;
  }
  if (os_page_size() != (iz)GUEST_WINDOW_PAGE_SIZE) {
    return nullptr;
  }
  if ((reserve_size & (WIN32_ALLOC_GRANULARITY - 1)) != 0 ||
      (backing_size & (os_page_size() - 1)) != 0 ||
      backing_size > (iz)0xFFFFFFFFu) {
    return nullptr;
  }
  if (!guest_window_load_api()) {
    return nullptr;
  }

  void* base = g_virtual_alloc2(nullptr, nullptr, (uz)reserve_size,
                                MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                PAGE_NOACCESS, nullptr, 0);
  if (!base) {
    return nullptr;
  }

  HANDLE section =
      CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                         (DWORD)backing_size, nullptr);
  if (!section) {
    VirtualFree(base, 0, MEM_RELEASE);
    return nullptr;
  }

  GuestWindow* window = push_struct(arena, GuestWindow);
  window->base = (u8*)base;
  window->size = reserve_size;
  window->backing_size = backing_size;
  window->backing = section;
  g_guest_window_count++;
  return window;
}

u32 guest_window_live_count() { return g_guest_window_count; }

void guest_window_destroy(GuestWindow* window) {
  if (!window) {
    return;
  }
  bool live = window->base != nullptr || window->backing != nullptr;
  // Splitting placeholders leaves the reservation as many separate
  // allocations. Restore each view's placeholder on unmap, then free every
  // reserved fragment: a single VirtualFree(base, 0, MEM_RELEASE) only
  // releases the allocation containing base and fails outright once the
  // base piece has been unmapped, leaking all remaining fragments.
  for (u32 i = 0; i < window->map_count; i++) {
    void* view = window->base + window->maps[i].guest_offset;
    g_unmap_view_ex(view, MEM_PRESERVE_PLACEHOLDER);
  }
  window->map_count = 0;
  window->view_count = 0;
  if (window->base) {
    u8* cursor = window->base;
    u8* end = cursor + window->size;
    while (cursor < end) {
      MEMORY_BASIC_INFORMATION info = {};
      if (VirtualQuery(cursor, &info, sizeof(info)) == 0 ||
          info.RegionSize == 0) {
        break;
      }
      if (info.State == MEM_RESERVE) {
        VirtualFree(info.BaseAddress, 0, MEM_RELEASE);
      }
      cursor = (u8*)info.BaseAddress + info.RegionSize;
    }
    window->base = nullptr;
  }
  if (window->backing) {
    CloseHandle((HANDLE)window->backing);
    window->backing = nullptr;
  }
  if (live) {
    g_guest_window_count--;
  }
}

bool guest_window_map(GuestWindow* window, iz backing_offset, u32 guest_offset,
                      iz size, bool writable) {
  if (!window || !window->base ||
      window->map_count >= GUEST_WINDOW_MAX_MAPS ||
      window->view_count >= GUEST_WINDOW_MAX_VIEWS) {
    return false;
  }
  iz page = os_page_size();
  if (!guest_window_map_range_valid(window, backing_offset, guest_offset, size,
                                    page)) {
    return false;
  }

  // A view must replace a placeholder of its own size. Splitting only works
  // at allocation granularity, so callers map 64 KiB or larger views.
  void* address = window->base + guest_offset;
  VirtualFree(address, (SIZE_T)size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
  void* result =
      g_map_view3(window->backing, GetCurrentProcess(), address,
                  (u64)backing_offset, (uz)size, MEM_REPLACE_PLACEHOLDER,
                  writable ? PAGE_READWRITE : PAGE_READONLY, nullptr, 0);
  if (!result) {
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
  iz page = os_page_size();
  if (!guest_window_protect_range_valid(window, guest_offset, size, page)) {
    return false;
  }

  DWORD protection = access == GuestWindowAccess::None   ? PAGE_NOACCESS
                     : access == GuestWindowAccess::Read ? PAGE_READONLY
                                                         : PAGE_READWRITE;
  DWORD old = 0;
  if (!VirtualProtect(window->base + guest_offset, (SIZE_T)size, protection,
                      &old)) {
    return false;
  }
  return guest_window_set_access(window, guest_offset, size, access);
}

bool file_map(Str path, FileMap* out) {
  CHECK(out);
  *out = {};
  if (path.len <= 0 || path.len >= FILE_PATH_CAPACITY) {
    return false;
  }

  char buffer[FILE_PATH_CAPACITY];
  mem_copy(buffer, path.data, path.len);
  buffer[path.len] = 0;

  HANDLE file = CreateFileA(buffer, GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return false;
  }
  bool keep = false;
  DEFER({
    if (!keep)
      CloseHandle(file);
  });

  LARGE_INTEGER size;
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
    return false;
  }

  HANDLE mapping =
      CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (!mapping) {
    return false;
  }
  DEFER({
    if (!keep)
      CloseHandle(mapping);
  });

  void* data = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
  if (!data) {
    return false;
  }
  DEFER({
    if (!keep)
      UnmapViewOfFile(data);
  });

  out->mapping = mapping;
  out->file = file;
  out->data = (u8 const*)data;
  out->size = (uz)size.QuadPart;
  keep = true;
  return true;
}

void file_unmap(FileMap* map) {
  if (!map) {
    return;
  }
  if (map->data) {
    UnmapViewOfFile((void const*)map->data);
  }
  if (map->mapping) {
    CloseHandle((HANDLE)map->mapping);
  }
  if (map->file) {
    CloseHandle((HANDLE)map->file);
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
  IN_ADDR address{};
  if (InetPtonA(AF_INET, text, &address) != 1) {
    return false;
  }
  *out = (u32)address.S_un.S_addr;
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

bool os_socket_init() {
  static bool initialized = []() -> bool {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return initialized;
}

OsSocket os_socket_listen(char const* host, u16 port, u16* bound_port) {
  if (!os_socket_init()) {
    return OS_SOCKET_INVALID;
  }
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) {
    return OS_SOCKET_INVALID;
  }
  BOOL reuse = TRUE;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (char const*)&reuse,
             sizeof(reuse));

  sockaddr_in address = {};
  if (!socket_address(host, port, &address)) {
    closesocket(listener);
    return OS_SOCKET_INVALID;
  }
  if (bind(listener, (sockaddr const*)&address, sizeof(address)) != 0 ||
      listen(listener, SOCKET_LISTEN_BACKLOG) != 0) {
    closesocket(listener);
    return OS_SOCKET_INVALID;
  }

  sockaddr_in actual = {};
  int actual_len = (int)sizeof(actual);
  if (getsockname(listener, (sockaddr*)&actual, &actual_len) == 0 &&
      bound_port) {
    *bound_port = ntohs(actual.sin_port);
  }
  return (OsSocket)(uintptr_t)listener;
}

OsSocket os_socket_connect(char const* host, u16 port) {
  if (!os_socket_init()) {
    return OS_SOCKET_INVALID;
  }
  SOCKET socket_handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket_handle == INVALID_SOCKET) {
    return OS_SOCKET_INVALID;
  }
  sockaddr_in address = {};
  if (!socket_address(host, port, &address)) {
    closesocket(socket_handle);
    return OS_SOCKET_INVALID;
  }
  if (connect(socket_handle, (sockaddr const*)&address, sizeof(address)) != 0) {
    closesocket(socket_handle);
    return OS_SOCKET_INVALID;
  }
  return (OsSocket)(uintptr_t)socket_handle;
}

static timeval socket_timeout(u32 timeout_ms) {
  timeval timeout = {};
  timeout.tv_sec = (long)(timeout_ms / 1000);
  timeout.tv_usec = (long)((timeout_ms % 1000) * 1000);
  return timeout;
}

OsSocket os_socket_accept(OsSocket listener, u32 timeout_ms) {
  if (listener == OS_SOCKET_INVALID) {
    return OS_SOCKET_INVALID;
  }
  fd_set set;
  FD_ZERO(&set);
  FD_SET((SOCKET)listener, &set);
  timeval timeout = socket_timeout(timeout_ms);
  int ready = select(0, &set, nullptr, nullptr, &timeout);
  if (ready <= 0) {
    return OS_SOCKET_INVALID;
  }
  SOCKET client = accept((SOCKET)listener, nullptr, nullptr);
  return client == INVALID_SOCKET ? OS_SOCKET_INVALID
                                  : (OsSocket)(uintptr_t)client;
}

bool os_socket_wait_readable(OsSocket socket_handle, u32 timeout_ms) {
  if (socket_handle == OS_SOCKET_INVALID) {
    return false;
  }
  fd_set set;
  FD_ZERO(&set);
  FD_SET((SOCKET)socket_handle, &set);
  timeval timeout = socket_timeout(timeout_ms);
  return select(0, &set, nullptr, nullptr, &timeout) > 0;
}

iz os_socket_recv(OsSocket socket_handle, void* data, iz cap) {
  if (socket_handle == OS_SOCKET_INVALID || cap <= 0) {
    return -1;
  }
  int received = recv((SOCKET)socket_handle, (char*)data, (int)cap, 0);
  return (iz)received;
}

iz os_socket_send(OsSocket socket_handle, void const* data, iz len) {
  if (socket_handle == OS_SOCKET_INVALID || len <= 0) {
    return 0;
  }
  int sent = send((SOCKET)socket_handle, (char const*)data, (int)len, 0);
  return (iz)sent;
}

void os_socket_close(OsSocket socket_handle) {
  if (socket_handle != OS_SOCKET_INVALID) {
    closesocket((SOCKET)socket_handle);
  }
}

static bool win32_wide_to_utf8(Arena* arena, wchar_t const* wide, Str* out) {
  int bytes =
      WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  if (bytes <= 0) {
    return false;
  }
  char* text = push_array(arena, char, (iz)bytes);
  if (!WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, bytes, nullptr,
                           nullptr)) {
    return false;
  }
  *out = {text, (iz)bytes - 1};
  return true;
}

// Settings live beside the executable, so the host needs its own directory.
bool os_executable_dir(Arena* arena, Str* out) {
  wchar_t buffer[FILE_PATH_CAPACITY];
  DWORD written = GetModuleFileNameW(
      nullptr, buffer, (DWORD)(sizeof(buffer) / sizeof(buffer[0])));
  if (written == 0 || written >= sizeof(buffer) / sizeof(buffer[0])) {
    return false;
  }
  wchar_t* slash = wcsrchr(buffer, L'\\');
  if (!slash) {
    return false;
  }
  *slash = L'\0';
  return win32_wide_to_utf8(arena, buffer, out);
}

static bool win32_wide_path(Str path, wchar_t* out, iz capacity) {
  if (path.len <= 0 || capacity <= 0) {
    return false;
  }
  int written = MultiByteToWideChar(CP_UTF8, 0, path.data, (int)path.len, out,
                                    (int)capacity - 1);
  if (written <= 0) {
    return false;
  }
  out[written] = L'\0';
  return true;
}

bool os_file_replace(Str from, Str to) {
  wchar_t wide_from[FILE_PATH_CAPACITY];
  wchar_t wide_to[FILE_PATH_CAPACITY];
  if (!win32_wide_path(from, wide_from, FILE_PATH_CAPACITY) ||
      !win32_wide_path(to, wide_to, FILE_PATH_CAPACITY)) {
    return false;
  }
  return MoveFileExW(wide_from, wide_to,
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool os_file_size(Str path, u64* out) {
  wchar_t wide[FILE_PATH_CAPACITY];
  if (!out || !win32_wide_path(path, wide, FILE_PATH_CAPACITY)) {
    return false;
  }
  WIN32_FILE_ATTRIBUTE_DATA data;
  if (!GetFileAttributesExW(wide, GetFileExInfoStandard, &data)) {
    return false;
  }
  if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    return false;
  }
  *out = ((u64)data.nFileSizeHigh << 32) | (u64)data.nFileSizeLow;
  return true;
}

static bool win32_skip_dir_entry(wchar_t const* name) {
  return (name[0] == L'.' && name[1] == L'\0') ||
         (name[0] == L'.' && name[1] == L'.' && name[2] == L'\0');
}

static bool win32_is_regular_entry(WIN32_FIND_DATAW const& data) {
  return (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
         !win32_skip_dir_entry(data.cFileName);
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

  wchar_t wide_dir[FILE_PATH_CAPACITY];
  if (!win32_wide_path(directory, wide_dir, FILE_PATH_CAPACITY)) {
    return false;
  }
  iz dir_len = (iz)wcslen(wide_dir);
  if (dir_len > 0 &&
      (wide_dir[dir_len - 1] == L'\\' || wide_dir[dir_len - 1] == L'/')) {
    dir_len--;
  }
  if (dir_len + 3 >= FILE_PATH_CAPACITY) {
    return false;
  }
  wchar_t pattern[FILE_PATH_CAPACITY];
  mem_copy(pattern, wide_dir, dir_len * (iz)sizeof(wchar_t));
  pattern[dir_len] = L'\\';
  pattern[dir_len + 1] = L'*';
  pattern[dir_len + 2] = L'\0';

  WIN32_FIND_DATAW data;
  HANDLE find = FindFirstFileW(pattern, &data);
  if (find == INVALID_HANDLE_VALUE) {
    DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_MORE_FILES;
  }

  u32 count = 0;
  bool ok = true;
  for (;;) {
    if (win32_is_regular_entry(data)) {
      count++;
    }
    if (!FindNextFileW(find, &data)) {
      if (GetLastError() != ERROR_NO_MORE_FILES) {
        ok = false;
      }
      break;
    }
  }
  FindClose(find);
  if (!ok || count == 0) {
    return ok;
  }

  Str* names = push_array(arena, Str, count);
  find = FindFirstFileW(pattern, &data);
  if (find == INVALID_HANDLE_VALUE) {
    return false;
  }
  u32 index = 0;
  for (;;) {
    if (win32_is_regular_entry(data) && index < count) {
      Str name;
      if (win32_wide_to_utf8(arena, data.cFileName, &name)) {
        names[index++] = name;
      }
    }
    if (!FindNextFileW(find, &data)) {
      break;
    }
  }
  FindClose(find);
  *out_names = names;
  *out_count = index;
  return true;
}
