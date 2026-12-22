#include "agent_protocol.h"
#include "base.h"
#include "bios_info.h"
#include "bios_scan.h"
#include "bit_field.h"
#include "md5.h"
#include "debug_server.h"
#include "debug_state.h"
#include "disc.h"
#include "guest_window.h"
#include "machine.h"
#include "mips_disasm.h"
#include "options.h"
#include "settings.h"
#include "sideload.h"

#if SLOP_ENABLE_JIT
#include "jit.h"
#endif
#include "log.h"
#include "raster.h"
#include "rsp.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

static void check(bool condition, char const* message) {
  if (!condition) {
    std::println(stderr, "FAIL: {}", message);
    std::abort();
  }
}

static void check_mode(bool condition, bool fastmem, char const* message) {
  if (!condition) {
    std::println(stderr, "FAIL ({}): {}", fastmem ? "fastmem" : "checked",
                 message);
    std::abort();
  }
}

static void test_str() {
  // The pure foundation helpers stay usable in constant expressions.
  static_assert(is_pow2(64));
  static_assert(align_up(5, 4) == 8);
  static_assert(align_down(5, 4) == 4);
  static_assert(align_up_to(5, 3) == 6);
  static_assert(width_mask(2) == 0xFFFFu);
  static_assert(str_is_empty(""));
  static_assert(str_trim("  x  ").len == 1);
  static_assert(str_equal_fold("AbC", "abc"));
  static_assert(str_cut("a=b", '=').ok);
  static_assert(str_cut("a=b", '=').head.len == 1);
  static_assert(str_cut("a=b", '=').tail.len == 1);
  static_assert(path_stem("a/b.txt").len == 1);
  static_assert(path_stem("a/b.txt").data[0] == 'b');

  Str s = "hello world";
  check(s.len == 11, "literal length");
  check(s == "hello world", "equality");
  check(s != "hello", "inequality");
  check(str_starts_with(s, "hello"), "starts_with");
  check(str_ends_with(s, "world"), "ends_with");
  check(str_find(s, "lo wo") == 3, "find");
  check(str_find(s, "nope") == -1, "find missing");
  check(str_find("", "") == 0, "find empty");
  check(str_contains(s, "world"), "contains");

  Str trimmed = str_trim("  \t hi \r\n");
  check(trimmed == "hi", "trim");

  Cut c = str_cut("a=b", '=');
  check(c.ok && c.head == "a" && c.tail == "b", "cut");
  Cut no_cut = str_cut("abc", '=');
  check(!no_cut.ok && no_cut.head == "abc" && no_cut.tail == "", "cut missing");

  check(str_equal_fold("HeLLo", "hello"), "case-folded equality");
  check(!str_equal_fold("hello", "hell"), "case-folded length");
  check(str_compare("a", "b") < 0, "compare less");
  check(str_compare("abc", "abc") == 0, "compare equal");
  check(str_compare("abcd", "abc") > 0, "compare greater");

  check(str_from_cstr(nullptr).len == 0, "null cstr");
  check(str_from_cstr("abc") == "abc", "cstr length");

  Str empty{};
  check(str_cut_head(empty, 0).len == 0, "cut empty");
  check(str_take_tail(empty, 0).len == 0, "take tail empty");
  check(str_trim(empty).len == 0, "trim empty");
  check(str_find(empty, "x") == -1, "find in empty");
  check(str_compare(empty, "a") < 0, "empty orders first");
}

enum class BitFieldTestOp : u8 { Nop, Add, Swc3 };

struct BitFieldTestWord {
  union {
    u32 packed;
    BitField<0, 8, u32> low;
    BitField<7, 5, u32> mid;
    BitField<0, 4, u32> nibble;
    BitField<0, 5, s32> small_signed;
    BitField<4, 5, s32> shifted_signed;
    BitField<16, 11, s32> vertex_y;
    BitField<0, 7, BitFieldTestOp, u32> op;
    BitField<0, 32, u32> whole;
  };
};

struct BitFieldTestWide {
  union {
    u64 packed;
    BitField<40, 9, u64> high;
  };
};

static void test_bit_field() {
  static_assert(sizeof(BitFieldTestWord) == 4, "view word keeps storage size");
  static_assert(std::is_trivially_copyable_v<BitFieldTestWord>,
                "packed word stays trivially copyable");
  static_assert(std::is_standard_layout_v<BitFieldTestWord>,
                "packed word stays standard-layout");
  static_assert(!std::is_copy_assignable_v<BitField<7, 5, u32>>,
                "field copy assignment is deleted");
  static_assert(std::is_copy_constructible_v<BitField<7, 5, u32>>,
                "field copy construction reads a snapshot");

  BitFieldTestWord w{};
  w.packed = 0x3C0;
  check((u32)w.mid == 7, "extract middle field");

  w.packed = 0;
  w.mid = 7;
  check(w.packed == 0x380, "insert middle field");

  w.packed = 0xFF;
  w.mid = 0;
  check(w.packed == 0x7F, "assignment preserves bits below the field");
  w.packed = 0xAB00;
  w.low = 0xCD;
  check(w.packed == 0xABCD, "insert preserves neighbouring field");

  w.packed = 0;
  w.nibble = 255;
  check((u32)w.nibble == 15, "overwide assignment truncates");
  check(w.packed == 0xF, "truncated bits only");

  w.packed = 0;
  w.mid = 5;
  w.mid |= 2;
  check((u32)w.mid == 7, "compound or assignment");
  w.mid &= 3;
  check((u32)w.mid == 3, "compound and assignment");
  check(w.packed == (3u << 7), "compound assignments stay in field");

  w.packed = 0b11101;
  check((s32)w.small_signed == -3, "signed field sign-extends");
  w.packed = 0;
  w.shifted_signed = -1;
  check(w.packed == 0x1F0, "negative assignment masks into field");
  check((s32)w.shifted_signed == -1, "negative value reads back");
  w.packed = 0;
  w.vertex_y = -1024;
  check(w.packed == 0x04000000, "11-bit signed field placement");
  check((s32)w.vertex_y == -1024, "11-bit signed field value");

  w.packed = 0;
  w.op = BitFieldTestOp::Swc3;
  check(w.op == BitFieldTestOp::Swc3, "enum field round-trip");
  check(w.op.value() == BitFieldTestOp::Swc3, "explicit value() accessor");

  w.packed = 0;
  w.whole = 0xDEADBEEFu;
  check(w.packed == 0xDEADBEEFu, "full-width field assignment");
  check((u32)w.whole == 0xDEADBEEFu, "full-width field read");

  BitFieldTestWide wide{};
  wide.high = 0x1FF;
  check(wide.packed == ((u64)0x1FF << 40), "64-bit storage placement");
  check((u64)wide.high == 0x1FF, "64-bit storage read");
}

static void test_arena() {
  Arena* a = arena_create(8 << 20, 64 << 10);
  check(a != nullptr, "arena create");
  check(a->cap >= (8 << 20) - ARENA_HEADER_OFFSET, "arena capacity");
  check(arena_pos(a) == 0, "initial position");

  u8* aligned = (u8*)arena_push(a, 1, 64);
  check(((uz)aligned & 63) == 0, "pointer alignment");
  check(arena_pos(a) >= 1, "position after push");

  u32* values = push_array(a, u32, 1024);
  for (iz i = 0; i < 1024; i++) {
    check(values[i] == 0, "zeroed array");
  }
  for (iz i = 0; i < 1024; i++) {
    values[i] = (u32)i;
  }
  for (iz i = 0; i < 1024; i++) {
    check(values[i] == (u32)i, "array write");
  }

  // Force several commit grains.
  iz big_len = 1 << 20;
  u8* big = push_bytes(a, big_len);
  check(big != nullptr, "large push");
  mem_set(big, 0xAB, big_len);
  check(big[0] == 0xAB && big[big_len - 1] == 0xAB,
        "committed memory writable");
  check(a->committed <= a->cap, "committed capacity");

  iz pos = arena_pos(a);
  {
    ScratchGuard guard{a};
    push_array(a, u64, 4096);
    check(arena_pos(a) > pos, "scratch allocation");
  }
  check(arena_pos(a) == pos, "scratch restore");

  Str cloned = str_clone(a, "cloned");
  check(cloned == "cloned", "clone");

  Str joined = str_join(a, "dir", "file");
  check(joined == "dir/file", "join");

  Str concatenated = str_concat(a, "foo", "bar");
  check(concatenated == "foobar", "concat");

  char* cstr = str_to_cstr(a, "abc");
  check(cstr[0] == 'a' && cstr[2] == 'c' && cstr[3] == 0, "to cstr");

  arena_clear(a);
  check(arena_pos(a) == 0, "clear");

  // Small reservation clamps to at least two pages.
  Arena* small = arena_create(0);
  check(small->cap > 0, "small arena");
  u8* small_bytes = push_bytes(small, 4096);
  mem_set(small_bytes, 0x5A, 4096);
  check(small_bytes[4095] == 0x5A, "small arena write");
  arena_destroy(small);

  // Commit grains need not be powers of two.
  iz page = os_page_size();
  Arena* odd_grain = arena_create(1 << 20, page * 3);
  u8* odd_bytes = push_bytes(odd_grain, page * 4);
  mem_set(odd_bytes, 0x3C, page * 4);
  check(odd_bytes[page * 4 - 1] == 0x3C, "non-power-of-two grain");
  arena_destroy(odd_grain);

  arena_destroy(a);
}

static void test_defer() {
  Arena* a = arena_create(1 << 20);
  iz pos = arena_pos(a);
  {
    DEFER({ arena_pop_to(a, pos); });
    push_bytes(a, 64);
    check(arena_pos(a) > pos, "defer allocates");
  }
  check(arena_pos(a) == pos, "defer restores on normal exit");

  iz early_pos = arena_pos(a);
  auto early = [&]() -> bool {
    DEFER({ arena_pop_to(a, early_pos); });
    push_bytes(a, 32);
    return false;
  };
  check(!early(), "defer early return result");
  check(arena_pos(a) == early_pos, "defer restores on early return");

  iz order[2] = {};
  iz n = 0;
  {
    DEFER({
      order[n] = 1;
      n++;
    });
    DEFER({
      order[n] = 2;
      n++;
    });
  }
  check(n == 2 && order[0] == 2 && order[1] == 1, "defer LIFO");

  using Guard = defer_detail::ScopedDefer<void (*)()>;
  static_assert(!std::is_copy_constructible_v<Guard>);
  static_assert(!std::is_move_constructible_v<Guard>);

  arena_destroy(a);
}

static void test_path_stem() {
  check(path_stem("CPUADDU.exe") == "CPUADDU", "stem bare");
  check(path_stem("roms/tests/CPUADDU.exe") == "CPUADDU", "stem slash");
  check(path_stem("C:\\games\\Crash.exe") == "Crash", "stem backslash");
  check(path_stem("noext") == "noext", "stem no extension");
  check(path_stem("") == "", "stem empty");
  check(path_stem("dir/") == "", "stem trailing separator");
}

static void test_gpu_display_start_x() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  // GP1(05h) carries a 10-bit halfword X and a 9-bit Y. X=512 must address
  // VRAM halfword 512, not 256 (the old field started at bit 1).
  // ps1_docs/gpu/display-control-commands-gp1.md
  gpu_write(&machine->gpu, 4, 0x05000000u | 512u | (100u << 10), 4);
  GpuDisplayArea const area = gpu_display_area(&machine->gpu);
  check(area.x == 512, "display start X keeps its low bit");
  check(area.y == 100, "display start Y");
  arena_destroy(arena);
}

static void test_machine_fastmem_fallback() {
  Arena* arena = arena_create(64 << 20);

  MachineConfig config{
      .fastmem = false,
  };
  Machine* fallback = machine_create(arena, config);
  check(fallback->bus.fastmem_base == nullptr, "fastmem off has no window");
  bus_write32(&fallback->bus, 0x00100000, 0x12345678);
  check(bus_read32(&fallback->bus, 0x00100000) == 0x12345678,
        "fastmem off uses arena RAM");

  Machine* windowed = machine_create(arena, MachineConfig{});
  if (windowed->bus.fastmem_base != nullptr) {
    check(windowed->bus.ram == windowed->bus.fastmem_base,
          "window RAM starts at the base");
    check(windowed->bus.bios == windowed->bus.fastmem_base + BUS_BIOS_BASE,
          "window BIOS view offset");
    check(windowed->bus.scratch != nullptr, "window scratch storage exists");
    bus_write32(&windowed->bus, 0x00100000, 0xCAFEBABE);
    check(bus_read32(&windowed->bus, 0x00100000) == 0xCAFEBABE,
          "window RAM round trip");
  }

  arena_destroy(arena);
}

#if defined(_WIN32)
// Destroying a windowed machine must release the entire placeholder
// reservation, not just the mapped views: every fragment left between views
// has to return to MEM_FREE.
static void test_guest_window_teardown_releases_reservation() {
  Arena* arena = arena_create(64 << 20);
  for (int i = 0; i < 3; i++) {
    Machine* machine = machine_create(arena, MachineConfig{});
    GuestWindow* window = machine->bus.window;
    if (window == nullptr) {
      machine_destroy(machine);
      continue;
    }
    void* base = window->base;
    machine_destroy(machine);
    MEMORY_BASIC_INFORMATION info = {};
    check(VirtualQuery(base, &info, sizeof(info)) != 0,
          "destroyed window range queryable");
    check(info.State == MEM_FREE,
          "destroyed window reservation fully released");
  }
  arena_destroy(arena);
}
#endif

static void write_u32le(u8* p, u32 value) {
  p[0] = (u8)value;
  p[1] = (u8)(value >> 8);
  p[2] = (u8)(value >> 16);
  p[3] = (u8)(value >> 24);
}

static void test_sideload_mirror_window() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  if (machine->bus.window != nullptr) {
    iz image_size = 0x800 + 0x20000;
    u8* image = push_array(arena, u8, image_size);
    mem_zero(image, image_size);
    mem_copy(image, "PS-X EXE", 8);
    write_u32le(image + 0x10, 0x800F0000); // entry
    write_u32le(image + 0x18, 0x800F0000); // load address: physical 0xF0000
    write_u32le(image + 0x1C, 0x20000);    // size ends past a 1 MiB mirror
    for (iz i = 0x800; i < image_size; i++) {
      image[i] = 0xAA;
    }

    bus_set_ram_mirror_size(&machine->bus, BUS_RAM_MIRROR_MIN);
    SlopExe exe = {};
    check(!slop_exe_load(machine, {(char const*)image, image_size}, &exe),
          "load past the mirror window is rejected");
    check(bus_read32(&machine->bus, 0x000F0000) == 0,
          "rejected load left RAM unchanged");

    bus_set_ram_mirror_size(&machine->bus, BUS_RAM_MIRROR_SIZE);
    check(slop_exe_load(machine, {(char const*)image, image_size}, &exe),
          "load inside the mirror window succeeds");
    check(bus_read32(&machine->bus, 0x000F0000) == 0xAAAAAAAA,
          "sideload copy landed");
  }
  arena_destroy(arena);
}

static void test_settings_vsync() {
  Arena* arena = arena_create(64 << 20);
  Str path = "slopstation_test_vsync.ini";

  Options saved{};
  check(saved.vsync, "vsync defaults on");
  saved.vsync = false;
  saved.controller[0] = str_from_cstr("0123456789ABCDEF0123456789ABCDEF");
  saved.controller[1] = str_from_cstr("0123456789ABCDEF0123456789ABCDEF:A1B2");
  saved.rumble_enabled = false;
  RecentMedia recent{};
  Str error;
  check(settings_save(arena, path, saved, recent, &error),
        "settings save succeeds");

  Options loaded{};
  Str warnings;
  settings_load(arena, path, &loaded, &recent, &warnings);
  check(!loaded.vsync, "stored vsync off survives a restart");
  check(str_compare(loaded.controller[0], saved.controller[0]) == 0,
        "stored port 1 controller identity survives a restart");
  check(str_compare(loaded.controller[1], saved.controller[1]) == 0,
        "stored port 2 controller identity with serial survives a restart");
  check(!loaded.rumble_enabled, "stored rumble setting survives a restart");

  Str damaged_text = "[video]\nvsync = banana\n";
  check(file_write(path, (u8 const*)damaged_text.data, damaged_text.len),
        "damaged settings written");
  Options damaged{};
  settings_load(arena, path, &damaged, &recent, &warnings);
  check(damaged.vsync, "damaged vsync value keeps the default");
  check(warnings.len > 0, "damaged vsync value warns");

  Str damaged_controller = "[controllers]\nport1 = not-a-controller\n";
  check(file_write(path, (u8 const*)damaged_controller.data,
                   damaged_controller.len),
        "damaged controller settings written");
  Options damaged_ctrl{};
  settings_load(arena, path, &damaged_ctrl, &recent, &warnings);
  check(damaged_ctrl.controller[0].len == 0,
        "damaged controller identity keeps automatic assignment");
  check(damaged_ctrl.rumble_enabled,
        "damaged controller section keeps rumble enabled");
  check(warnings.len > 0, "damaged controller identity warns");

  std::remove(str_to_cstr(arena, path));
  arena_destroy(arena);
}

static void test_settings_fast_boot() {
  Arena* arena = arena_create(64 << 20);
  Str path = "slopstation_test_fast_boot.ini";
  RecentMedia recent{};
  Str error;

  Options saved{};
  check(!saved.fast_boot, "fast boot defaults off");
  saved.fast_boot = true;
  check(settings_save(arena, path, saved, recent, &error),
        "fast boot settings save succeeds");

  Options loaded{};
  Str warnings;
  settings_load(arena, path, &loaded, &recent, &warnings);
  check(loaded.fast_boot, "stored fast boot on survives a restart");

  saved.fast_boot = false;
  check(settings_save(arena, path, saved, recent, &error),
        "fast boot off settings save succeeds");
  Options loaded_off{};
  loaded_off.fast_boot = true;
  settings_load(arena, path, &loaded_off, &recent, &warnings);
  check(!loaded_off.fast_boot, "stored fast boot off survives a restart");

  Str damaged_text = "[emulation]\nfast_boot = banana\n";
  check(file_write(path, (u8 const*)damaged_text.data, damaged_text.len),
        "damaged fast boot settings written");
  Options damaged{};
  settings_load(arena, path, &damaged, &recent, &warnings);
  check(!damaged.fast_boot, "damaged fast boot value keeps the default");
  check(warnings.len > 0, "damaged fast boot value warns");

  std::remove(str_to_cstr(arena, path));
  arena_destroy(arena);
}

static void test_md5() {
  struct Vector {
    char const* input;
    char const* expected;
  };
  static constexpr Vector vectors[] = {
      {"", "d41d8cd98f00b204e9800998ecf8427e"},
      {"abc", "900150983cd24fb0d6963f7d28e17f72"},
      {"message digest", "f96b697d7cb7938d525a2f31aaf161d0"},
      {"abcdefghijklmnopqrstuvwxyz",
       "c3fcd3d76192e4007dfb496cca67e13b"},
  };
  for (Vector const& vector : vectors) {
    char hex[33];
    md5_hex(md5_hash((u8 const*)vector.input,
                     (iz)std::strlen(vector.input)),
            hex);
    check(std::strcmp(hex, vector.expected) == 0,
          "MD5 matches standard test vector");
  }
}

static bool is_lower_hex_32(char const* text) {
  if (!text || std::strlen(text) != 32) {
    return false;
  }
  for (int i = 0; i < 32; i++) {
    char c = text[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

static void test_known_bios_table() {
  u32 count = 0;
  KnownBios const* table = bios_known_table(&count);
  check(table != nullptr && count >= 20, "known PS1 BIOS table populated");
  for (u32 i = 0; i < count; i++) {
    KnownBios const& entry = table[i];
    check(entry.description && entry.version,
          "known BIOS entry has model and version");
    check(is_lower_hex_32(entry.md5), "known BIOS MD5 is 32 hex digits");
    check(entry.fast_boot == BiosFastBootType::Type1,
          "known PS1 BIOS uses fast boot type 1");
    for (u32 j = 0; j < i; j++) {
      check(std::strcmp(entry.md5, table[j].md5) != 0,
            "known BIOS hashes are unique");
    }
  }

  Arena* arena = arena_create(1 << 20);
  u8* zero = push_array(arena, u8, BUS_BIOS_SIZE);
  mem_zero(zero, BUS_BIOS_SIZE);
  check(bios_identify(zero, BUS_BIOS_SIZE) == nullptr,
        "unknown 512 KiB BIOS is not identified");
  check(bios_identify(zero, BUS_BIOS_SIZE - 1) == nullptr,
        "short image is not identified");
  check(bios_identify(nullptr, BUS_BIOS_SIZE) == nullptr,
        "missing image is not identified");
  arena_destroy(arena);
}

static void test_bios_scan_directory() {
  Arena* arena = arena_create(16 << 20);
  Str a_path = "slopstation_test_bios_a.bin";
  Str b_path = "slopstation_test_bios_b.bin";
  Str small_path = "slopstation_test_bios_small.bin";
  u8* data = push_array(arena, u8, BUS_BIOS_SIZE);
  mem_zero(data, BUS_BIOS_SIZE);
  check(file_write(a_path, data, BUS_BIOS_SIZE), "512 KiB BIOS a written");
  check(file_write(b_path, data, BUS_BIOS_SIZE), "512 KiB BIOS b written");
  check(file_write(small_path, data, 16), "small non-BIOS written");

  BiosFileList list{};
  bios_find_in_directory(arena, ".", &list);
  bool found_a = false;
  bool found_b = false;
  bool found_small = false;
  for (u32 i = 0; i < list.count; i++) {
    BiosFile const& entry = list.entries[i];
    check(file_exists(entry.path), "found BIOS path exists");
    if (str_compare(entry.name, a_path) == 0) {
      found_a = true;
    } else if (str_compare(entry.name, b_path) == 0) {
      found_b = true;
    } else if (str_compare(entry.name, small_path) == 0) {
      found_small = true;
    }
    if (i > 0) {
      check(str_compare(list.entries[i - 1].name, entry.name) <= 0,
            "BIOS candidates sorted by name");
    }
  }
  check(found_a && found_b, "512 KiB files found beside the directory scan");
  check(!found_small, "non-512 KiB file ignored");

  Str exe_dir;
  if (os_executable_dir(arena, &exe_dir)) {
    Str beside_name = "slopstation_test_beside_bios.bin";
    Str beside = str_join(arena, exe_dir, beside_name);
    check(file_write(beside, data, BUS_BIOS_SIZE),
          "512 KiB BIOS beside executable written");
    BiosFileList beside_list{};
    bios_find_beside_executable(arena, &beside_list);
    bool found_beside = false;
    for (u32 i = 0; i < beside_list.count; i++) {
      if (str_compare(beside_list.entries[i].name, beside_name) == 0) {
        found_beside = true;
        check(file_exists(beside_list.entries[i].path),
              "beside-executable BIOS path exists");
      }
    }
    check(found_beside, "512 KiB file beside executable found");
    std::remove(str_to_cstr(arena, beside));
  }

  std::remove(str_to_cstr(arena, a_path));
  std::remove(str_to_cstr(arena, b_path));
  std::remove(str_to_cstr(arena, small_path));
  arena_destroy(arena);
}

static void test_fast_boot_options() {
  static char prog[] = "slopstation";
  static char fast[] = "--fast-boot";
  static char no_fast[] = "--no-fast-boot";
  for (FrontendKind frontend : {FrontendKind::Cli, FrontendKind::App}) {
    {
      char* argv[] = {prog};
      Options options{};
      check(options_parse(1, argv, frontend, &options) == 0,
            "bare options parse");
      check(!options.fast_boot, "fast boot defaults off");
    }
    {
      char* argv[] = {prog, fast};
      Options options{};
      check(options_parse(2, argv, frontend, &options) == 0,
            "--fast-boot parses");
      check(options.fast_boot, "--fast-boot enables fast boot");
    }
    {
      char* argv[] = {prog, no_fast};
      Options options{};
      check(options_parse(2, argv, frontend, &options) == 0,
            "--no-fast-boot parses");
      check(!options.fast_boot, "--no-fast-boot disables fast boot");
    }
    {
      char* argv[] = {prog, fast, no_fast};
      Options options{};
      check(options_parse(3, argv, frontend, &options) == 0,
            "fast boot flags parse");
      check(!options.fast_boot, "last fast boot flag wins");
    }
    {
      char* argv[] = {prog, no_fast, fast};
      Options options{};
      check(options_parse(3, argv, frontend, &options) == 0,
            "fast boot flags parse reversed");
      check(options.fast_boot, "last fast boot flag wins reversed");
    }
  }
}

static void test_guest_window_layout() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  GuestWindow* window = machine->bus.window;
  if (window != nullptr) {
    check(window->size == ((iz)4 << 30), "window reserves the 4 GiB guest VA");
    // ps1_docs/system/memorymap.md. The window is indexed by guest virtual
    // address: RAM and BIOS mirrors live at their KUSEG/KSEG0/KSEG1 aliases.
    check(guest_window_contains(window, 0x00000000u, 8 << 20),
          "window KUSEG RAM mirrors");
    check(guest_window_contains(window, 0x80000000u, 8 << 20),
          "window KSEG0 RAM mirrors");
    check(guest_window_contains(window, 0xA0000000u, 8 << 20),
          "window KSEG1 RAM mirrors");
    check(guest_window_contains(window, BUS_BIOS_BASE, BUS_BIOS_SIZE),
          "window KUSEG BIOS");
    check(guest_window_contains(window, 0x9FC00000u, BUS_BIOS_SIZE),
          "window KSEG0 BIOS");
    check(guest_window_contains(window, 0xBFC00000u, BUS_BIOS_SIZE),
          "window KSEG1 BIOS");
    check(!guest_window_contains(window, 0x1F800000u, 0x1000),
          "window has no scratch view");
    check(!guest_window_contains(window, 0x9F800000u, 0x1000),
          "window has no KSEG0 scratch view");

    check(!guest_window_contains(window, 0x20000000u, 4),
          "window KUSEG hole 0x2000");
    check(!guest_window_contains(window, 0x40000000u, 4),
          "window KUSEG hole 0x4000");
    check(!guest_window_contains(window, 0x60000000u, 4),
          "window KUSEG hole 0x6000");
    check(!guest_window_contains(window, 0xC0000000u, 4), "window KSEG2 guard");
    check(!guest_window_contains(window, 0xBF800000u, 4),
          "window KSEG1 scratch guard");
    check(!guest_window_contains(window, 0x1F801000u, 4), "window I/O guard");
    check(!guest_window_contains(window, 0x1F802000u, 4), "window DEV8 guard");
    check(!guest_window_contains(window, 0x1FA00000u, 4), "window EXP3 guard");
    check(!guest_window_contains(window, 0x1F000000u, 4), "window EXP1 guard");

    Bus* bus = &machine->bus;
    bus->fault = false;
    (void)bus_read32(bus, 0x20000000u);
    check(bus->fault, "checked KUSEG hole faults");
    bus->fault = false;
    (void)bus_read32(bus, 0xC0000000u);
    check(bus->fault, "checked KSEG2 faults");
    bus->fault = false;
    (void)bus_read32(bus, 0xBF800000u);
    check(bus->fault, "checked KSEG1 scratch faults");
    bus->fault = false;
    (void)bus_read32(bus, 0x1F800400u);
    check(bus->fault, "checked scratch tail faults");
  }
  arena_destroy(arena);
}

static void test_bus_fastmem_surface() {
  Arena* arena = arena_create(64 << 20);

  MachineConfig off_config{
      .fastmem = false,
  };
  Machine* fallback = machine_create(arena, off_config);
  check(bus_fastmem_base(&fallback->bus) == nullptr,
        "fallback has no fastmem base");
  check(!bus_can_fastmem(&fallback->bus, 0x00100000u, 4, false),
        "fallback rejects fastmem reads");

  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  if (bus->fastmem_base != nullptr) {
    check(bus_fastmem_base(bus) == bus->fastmem_base, "fastmem base accessor");
    check(bus_can_fastmem(bus, 0x00100000u, 4, false),
          "fastmem KUSEG RAM read");
    check(bus_can_fastmem(bus, 0x80100000u, 2, true),
          "fastmem KSEG0 RAM write");
    check(bus_can_fastmem(bus, 0xA0100000u, 1, true), "fastmem KSEG1 RAM byte");
    check(bus_can_fastmem(bus, BUS_BIOS_BASE, 4, false),
          "fastmem KUSEG BIOS read");
    check(bus_can_fastmem(bus, 0x9FC00000u, 4, false),
          "fastmem KSEG0 BIOS read");
    check(bus_can_fastmem(bus, 0xBFC00000u, 4, false),
          "fastmem KSEG1 BIOS read");

    check(!bus_can_fastmem(bus, BUS_BIOS_BASE, 4, true),
          "fastmem rejects BIOS writes");
    check(!bus_can_fastmem(bus, 0x1F800000u, 4, false),
          "fastmem rejects scratch");
    check(!bus_can_fastmem(bus, 0x9F800000u, 4, false),
          "fastmem rejects KSEG0 scratch");
    check(!bus_can_fastmem(bus, 0x20000000u, 4, false),
          "fastmem rejects KUSEG hole");
    check(!bus_can_fastmem(bus, 0xC0000000u, 4, false),
          "fastmem rejects KSEG2");
    check(!bus_can_fastmem(bus, 0x1F801000u, 4, false), "fastmem rejects I/O");
    check(!bus_can_fastmem(bus, 0x00100002u, 4, false),
          "fastmem rejects misaligned");
    check(!bus_can_fastmem(bus, 0x00100000u, 3, false),
          "fastmem rejects width 3");
    check(!bus_can_fastmem(bus, BUS_RAM_MIRROR_SIZE, 4, false),
          "fastmem rejects past mirror");

    bus_write_checked(bus, 0x00100000u, 0xA1B2C3D4u, 4);
    check(bus_read_checked(bus, 0x00100000u, 4) == 0xA1B2C3D4u,
          "checked RAM round trip");
    check(*(u32*)(bus->fastmem_base + 0x00100000u) == 0xA1B2C3D4u,
          "checked writes reach the window");

    u32 host_value = 0x55667788u;
    mem_copy(bus->fastmem_base + 0x00100004u, &host_value, sizeof(host_value));
    check(bus_read_checked(bus, 0xA0100004u, 4) == 0x55667788u,
          "window writes reach the checked path");

    bus->fault = false;
    (void)bus_read_checked(bus, 0x00100000u, 3);
    check(bus->fault, "checked access rejects width 3");
  }

  arena_destroy(arena);
}

static void test_guest_window_mirrors() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  GuestWindow* window = bus->window;
  if (window != nullptr) {
    // Default: an 8 MiB RAM mirror and the 512 KiB BIOS image through every
    // KUSEG/KSEG0/KSEG1 alias.
    u32 const ram_aliases[] = {0x00000000u, 0x80000000u, 0xA0000000u};
    for (u32 i = 0; i < countof(ram_aliases); i++) {
      check(
          guest_window_contains(window, ram_aliases[i] + 0x00600000u, 4, true),
          "window RAM mirror default");
      check(bus_can_fastmem(bus, ram_aliases[i] + 0x00600000u, 4, true),
            "fastmem RAM mirror default");
      check(!guest_window_contains(window, ram_aliases[i] + 0x00800000u, 4),
            "fastmem RAM guard default");
      check(!bus_can_fastmem(bus, ram_aliases[i] + 0x00800000u, 4, true),
            "fastmem rejects RAM guard default");
    }
    check(!guest_window_contains(window, 0x20000000u, 4),
          "window KUSEG hole guard");

    // DRAM_CTRL shrinks the mirror to a single 2 MiB bank.
    bus_write32(bus, 0x1F801060, 0x00000888);
    for (u32 i = 0; i < countof(ram_aliases); i++) {
      check(!guest_window_contains(window, ram_aliases[i] + 0x00600000u, 4),
            "window RAM shrink guard");
      check(!guest_window_contains(window, ram_aliases[i] + 0x00200000u, 4),
            "window guards above the bank");
      check(
          guest_window_contains(window, ram_aliases[i] + 0x001FFFFCu, 4, true),
          "window keeps the low bank");
      check(!bus_can_fastmem(bus, ram_aliases[i] + 0x00600000u, 4, false),
            "fastmem rejects shrunk RAM");
    }
    bus_write32(bus, 0x100000u, 0x55667788u);
    check(*(u32*)(bus->fastmem_base + 0x100000u) == 0x55667788u,
          "shrink keeps KUSEG window coherence");
    check(*(u32*)(bus->fastmem_base + 0x80100000u) == 0x55667788u,
          "shrink keeps KSEG0 window coherence");
    check(*(u32*)(bus->fastmem_base + 0xA0100000u) == 0x55667788u,
          "shrink keeps KSEG1 window coherence");

    bus_write32(bus, 0x1F801060, 0x00000B88);
    for (u32 i = 0; i < countof(ram_aliases); i++) {
      check(
          guest_window_contains(window, ram_aliases[i] + 0x00600000u, 4, true),
          "window RAM restore");
      check(bus_can_fastmem(bus, ram_aliases[i] + 0x00600000u, 4, true),
            "fastmem RAM restore");
    }

    // DEV2 with 22 address bits mirrors the BIOS through the last 4 MiB of
    // every segment alias.
    u32 const bios_aliases[] = {BUS_BIOS_BASE, 0x9FC00000u, 0xBFC00000u};
    u32 const bios_mirror_offsets[] = {0x1FF00000u, 0x9FF00000u, 0xBFF00000u};
    check(!bus->bios_mirror_enabled, "bios mirror off by default");
    for (u32 i = 0; i < countof(bios_mirror_offsets); i++) {
      check(!guest_window_contains(window, bios_mirror_offsets[i], 4),
            "window BIOS guard");
      check(!bus_can_fastmem(bus, bios_mirror_offsets[i], 4, false),
            "fastmem BIOS mirror off");
    }
    bus_write32(bus, 0x1F801010, 0x0016243Fu);
    check(bus->bios_mirror_enabled, "dev2 enables the bios mirror");
    for (u32 i = 0; i < countof(bios_mirror_offsets); i++) {
      check(guest_window_contains(window, bios_mirror_offsets[i], 4),
            "window BIOS mirror");
      check(bus_can_fastmem(bus, bios_mirror_offsets[i], 1, false),
            "fastmem BIOS mirror read");
      check(!bus_can_fastmem(bus, bios_mirror_offsets[i], 1, true),
            "fastmem rejects mirror writes");
      check(*(u32*)(bus->fastmem_base + bios_mirror_offsets[i]) ==
                *(u32*)(bus->fastmem_base + bios_aliases[i]),
            "bios mirror content");
    }

    bus_write32(bus, 0x1F801010, 0x0013243Fu);
    check(!bus->bios_mirror_enabled, "dev2 disables the bios mirror");
    for (u32 i = 0; i < countof(bios_mirror_offsets); i++) {
      check(!guest_window_contains(window, bios_mirror_offsets[i], 4),
            "window BIOS guard restored");
    }
  }
  arena_destroy(arena);
}

static void test_fastmem_coherence() {
  Arena* arena = arena_create(64 << 20);
  Arena* other_arena = arena_create(64 << 20);

  u32 bios_word = 0x12345678u;
  MachineConfig config{
      .bios = (u8 const*)&bios_word,
      .bios_len = (iz)sizeof(bios_word),
  };
  Machine* machine = machine_create(arena, config);
  Machine* other = machine_create(other_arena, MachineConfig{});
  Bus* bus = &machine->bus;
  if (bus->fastmem_base != nullptr && other->bus.fastmem_base != nullptr) {
    check(bus->fastmem_base != other->bus.fastmem_base,
          "windows are per machine");

    // LUT stores must land in the matching guest-VA window view. Segment
    // aliases share the same backing bytes.
    bus_write32(bus, 0x00100000u, 0x11223344u);
    check(*(u32*)(bus->fastmem_base + 0x00100000u) == 0x11223344u,
          "LUT write reaches the KUSEG RAM view");
    check(*(u32*)(bus->fastmem_base + 0x80100000u) == 0x11223344u,
          "LUT write reaches the KSEG0 RAM view");
    check(*(u32*)(bus->fastmem_base + 0xA0100000u) == 0x11223344u,
          "LUT write reaches the KSEG1 RAM view");
    check(bus_can_fastmem(bus, 0x80100000u, 4, false),
          "KSEG0 RAM alias is fastmem-eligible");
    check(bus_can_fastmem(bus, 0xA0100000u, 4, false),
          "KSEG1 RAM alias is fastmem-eligible");

    // Window stores must be visible through the LUT and other aliases.
    u32 value = 0x55667788u;
    mem_copy(bus->fastmem_base + 0x00100004u, &value, sizeof(value));
    check(bus_read32(bus, 0x00100004u) == value,
          "window write reaches the KUSEG LUT");
    check(bus_read32(bus, 0x80100004u) == value,
          "window write reaches the KSEG0 LUT");
    check(bus_read32(bus, 0xA0100004u) == value,
          "window write reaches the KSEG1 LUT");

    // BIOS reads agree through the LUT and every window alias.
    check(bus_read32(bus, BUS_BIOS_BASE) == bios_word,
          "BIOS load through the LUT");
    check(*(u32*)(bus->fastmem_base + BUS_BIOS_BASE) == bios_word,
          "BIOS load through the KUSEG window");
    check(*(u32*)(bus->fastmem_base + 0x9FC00000u) == bios_word,
          "BIOS load through the KSEG0 window");
    check(*(u32*)(bus->fastmem_base + 0xBFC00000u) == bios_word,
          "BIOS load through the KSEG1 window");
    check(bus_can_fastmem(bus, 0xBFC00000u, 4, false),
          "KSEG1 BIOS alias is fastmem-eligible");

    // A BIOS store is discarded, not written into the shared view.
    bus_write32(bus, BUS_BIOS_BASE, ~bios_word);
    check(*(u32*)(bus->fastmem_base + BUS_BIOS_BASE) == bios_word,
          "BIOS write is discarded");
    check(bus_read32(bus, BUS_BIOS_BASE) == bios_word,
          "BIOS read after the discarded write");

    // With the DEV2 mirror on, the LUT and the window see the same image.
    u32 const bios_mirror_offset = 0x1FF00000u;
    bus_write32(bus, 0x1F801010u, 0x0016243Fu);
    check(bus_read32(bus, 0x1FF00000u) == bios_word,
          "BIOS mirror through the LUT");
    check(*(u32*)(bus->fastmem_base + bios_mirror_offset) == bios_word,
          "BIOS mirror through the window");
    check(*(u32*)(bus->fastmem_base + 0x9FF00000u) == bios_word,
          "BIOS mirror through the KSEG0 window");
    check(*(u32*)(bus->fastmem_base + 0xBFF00000u) == bios_word,
          "BIOS mirror through the KSEG1 window");

    // Window-backed machines do not share RAM.
    bus_write32(&other->bus, 0x00100000u, 0xDEADBEEFu);
    check(bus_read32(&other->bus, 0x00100000u) == 0xDEADBEEFu,
          "second machine RAM");
    check(*(u32*)(bus->fastmem_base + 0x00100000u) == 0x11223344u,
          "machines do not share RAM");
  }

  arena_destroy(other_arena);
  arena_destroy(arena);
}

static void test_memory_map_mode(bool fastmem) {
  Arena* arena = arena_create(64 << 20);
  u32 bios_word = 0x12345678u;
  MachineConfig config{
      .bios = (u8 const*)&bios_word,
      .bios_len = (iz)sizeof(bios_word),
      .fastmem = fastmem,
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;

  bus->fault = false;
  bus_write32(bus, 0x00100000, 0xAABBCCDDu);
  check_mode(bus_read32(bus, 0x00100000) == 0xAABBCCDDu, fastmem, "RAM KUSEG");
  check_mode(bus_read32(bus, 0x80100000) == 0xAABBCCDDu, fastmem, "RAM KSEG0");
  check_mode(bus_read32(bus, 0xA0100000) == 0xAABBCCDDu, fastmem, "RAM KSEG1");

  u32 const holes[] = {0x20000000u, 0x40000000u, 0x60000000u, 0xC0000000u};
  for (u32 i = 0; i < countof(holes); i++) {
    bus->fault = false;
    (void)bus_read32(bus, holes[i]);
    check_mode(bus->fault, fastmem, "hole read faults");
    bus->fault = false;
    bus_write32(bus, holes[i], 1);
    check_mode(bus->fault, fastmem, "hole write faults");
  }

  bus->fault = false;
  bus_write32(bus, 0x1F800000, 0x11223344u);
  check_mode(bus_read32(bus, 0x1F800000) == 0x11223344u, fastmem,
             "scratch KUSEG");
  bus_write32(bus, 0x9F800000, 0x55667788u);
  check_mode(bus_read32(bus, 0x1F800000) == 0x55667788u, fastmem,
             "scratch KSEG0 alias");
  bus->fault = false;
  (void)bus_read32(bus, 0x1F800400);
  check_mode(bus->fault, fastmem, "scratch tail faults");
  bus->fault = false;
  (void)bus_read32(bus, 0xBF800000);
  check_mode(bus->fault, fastmem, "KSEG1 scratch faults");

  check_mode(bus_read32(bus, 0x1FC00000) == bios_word, fastmem, "BIOS KUSEG");
  check_mode(bus_read32(bus, 0x9FC00000) == bios_word, fastmem, "BIOS KSEG0");
  check_mode(bus_read32(bus, 0xBFC00000) == bios_word, fastmem, "BIOS KSEG1");
  bus_write32(bus, 0x1FC00000, 0);
  check_mode(bus_read32(bus, 0x1FC00000) == bios_word, fastmem,
             "BIOS write discarded");

  bus->fault = false;
  check_mode(bus_read32(bus, 0x1F801070) == 0, fastmem, "I/O read");
  check_mode(!bus->fault, fastmem, "I/O read does not fault");
  check_mode(bus_read32(bus, 0x1F000000) == 0xFFFFFFFFu, fastmem, "EXP1 dummy");
  check_mode(bus_read32(bus, 0x1FA00000) == 0xFFFFFFFFu, fastmem, "EXP3 dummy");
  check_mode(bus_read32(bus, 0x1F802000) == 0xFFFFFFFFu, fastmem, "DEV8 dummy");

  bus->fault = false;
  (void)bus_read32(bus, 0xFFFFFFFCu);
  check_mode(bus->fault, fastmem, "KSEG2 top faults");

  machine_destroy(machine);
  arena_destroy(arena);
}

static void test_memory_map() {
  test_memory_map_mode(false);
  test_memory_map_mode(true);
}

static void test_machine_lifetime() {
  u32 before = guest_window_live_count();
  for (u32 i = 0; i < 16; i++) {
    Arena* arena = arena_create(64 << 20);
    Machine* machine = machine_create(arena, MachineConfig{});
    (void)machine;
    arena_destroy(arena);
  }
  check(guest_window_live_count() == before,
        "machine lifetime releases guest windows");
}

static void test_guest_window() {
  Arena* arena = arena_create(64 << 20);
  GuestWindow* window = guest_window_create(arena, 4 << 20, 128 << 10);
  if (window != nullptr) {
    check(window->base != nullptr, "guest window reserved");
    check(guest_window_map(window, 0, 0, 64 << 10, true),
          "guest window maps a writable view");
    window->base[0] = 0x5A;
    window->base[(64 << 10) - 1] = 0xA5;
    check(window->base[0] == 0x5A && window->base[(64 << 10) - 1] == 0xA5,
          "guest window view round trip");
    check(guest_window_protect(window, 0, 64 << 10, GuestWindowAccess::Read),
          "guest window protects a view");
    check(guest_window_map(window, 64 << 10, 64 << 10, 64 << 10, true),
          "guest window maps a second view");
    window->base[64 << 10] = 0x11;
    check(window->base[64 << 10] == 0x11,
          "guest window second view round trip");
    guest_window_destroy(window);
  }
  arena_destroy(arena);
}

static void test_bus_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(bus_data_cycles(&machine->bus, 0x00100000) == 7, "ram data cycles");
  check(bus_data_cycles(&machine->bus, 0x80100000) == 7,
        "kseg0 ram data cycles");
  check(bus_data_cycles(&machine->bus, 0xA0100000) == 7,
        "kseg1 ram data cycles");
  check(bus_data_cycles(&machine->bus, 0x1F800000) == 1,
        "scratchpad data cycles");
  check(bus_data_cycles(&machine->bus, 0x1F801070) == 5, "on-die data cycles");
  check(bus_data_cycles(&machine->bus, 0xBFC00000) == 27, "bios data cycles");
  check(bus_fetch_cycles(&machine->bus, 0x00100000) == 1,
        "cached fetch cycles");
  check(bus_fetch_cycles(&machine->bus, 0x80100000) == 1, "kseg0 fetch cycles");
  check(bus_fetch_cycles(&machine->bus, 0xA0100000) == 7,
        "kseg1 ram fetch cycles");
  check(bus_fetch_cycles(&machine->bus, 0xBFC00000) == 27, "bios fetch cycles");
  check(bus_is_cached(0x00100000) && bus_is_cached(0x80100000) &&
            !bus_is_cached(0xA0100000) && !bus_is_cached(0xBFC00000),
        "cached region predicate");

  bus_write32(&machine->bus, 0x1F801020, 0x0000132C);
  check(bus_data_cycles(&machine->bus, 0xBFC00000) == 33,
        "bios slow access cost");
  check(bus_data_cycles(&machine->bus, 0x00100000) == 7 &&
            bus_data_cycles(&machine->bus, 0x1F801070) == 5,
        "bios cycle change keeps RAM and I/O costs");
  bus_write32(&machine->bus, 0x1F801020, 0x00031125);
  check(bus_data_cycles(&machine->bus, 0xBFC00000) == 27,
        "bios fast access cost");

  // A BIOS mirror spans many pages; a cycle change must update all of them.
  bus_set_bios_mirror(&machine->bus, true);
  bus_set_bios_cycles(&machine->bus, 33);
  check(bus_data_cycles(&machine->bus, 0xBFC00000) == 33 &&
            bus_data_cycles(&machine->bus, 0xBFF00000) == 33,
        "bios mirror pages get the updated slow cost");
  bus_set_bios_cycles(&machine->bus, 27);
  check(bus_data_cycles(&machine->bus, 0xBFC00000) == 27 &&
            bus_data_cycles(&machine->bus, 0xBFF00000) == 27,
        "bios mirror pages get the updated fast cost");

  arena_destroy(arena);
}

// ps1_docs/system/memorycontrol.md: DRAM_CTRL bits 8-11 select the bank sizes
// and therefore the extent of the RAM mirror.
static void test_bus_dram_ctrl() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;

  check(bus_read32(bus, 0x1F801060) == 0x00000B88, "dram ctrl reset value");
  check(bus->ram_mirror_size == BUS_RAM_MIRROR_SIZE, "default mirror is 8 MiB");

  bus_write32(bus, 0x000000, 0x11223344);
  check(bus_read32(bus, 0x600000) == 0x11223344, "6 MiB aliases the low 2 MiB");

  // A single 2 MiB bank drops the mirrors above 2 MiB.
  bus_write32(bus, 0x1F801060, 0x00000888);
  check(bus_read32(bus, 0x1F801060) == 0x00000888, "dram ctrl reads back");
  check(bus->ram_mirror_size == 0x200000, "2 MiB bank shrinks the window");
  bus->fault = false;
  bus_read32(bus, 0x600000);
  check(bus->fault, "6 MiB is no longer RAM after the shrink");
  bus_write32(bus, 0x100000, 0x55667788);
  check(bus_read32(bus, 0x100000) == 0x55667788,
        "the surviving 2 MiB bank is still RAM");

  // Restoring the BIOS value brings the mirrors back.
  bus_write32(bus, 0x1F801060, 0x00000B88);
  check(bus->ram_mirror_size == BUS_RAM_MIRROR_SIZE, "default window restored");
  check(bus_read32(bus, 0x600000) == 0x11223344, "6 MiB aliases again");

  arena_destroy(arena);
}

static void test_bus_generation() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;

  u32 generation = bus->code_generation;
  bus->immediate = false;
  bus_write32(bus, 0xFFFE0130, 0);
  check(bus->code_generation == generation + 1,
        "cache flush bumps code generation");
  check(bus->immediate, "cache flush sets immediate");

  generation = bus->code_generation;
  bus->immediate = false;
  bus_write32(bus, 0x1F801810, 0);
  check(bus->code_generation == generation,
        "GPU write keeps code generation");
  check(!bus->immediate, "GPU write keeps block running");

  generation = bus->code_generation;
  bus->immediate = false;
  bus_write32(bus, 0x1F801100, 0);
  check(bus->code_generation == generation,
        "device write keeps code generation");
  check(bus->immediate, "non-GPU device write sets immediate");

  generation = bus->code_generation;
  bus->immediate = false;
  bus_write32(bus, 0x1F800000, 0x12345678);
  check(bus->code_generation == generation, "scratchpad keeps code generation");
  check(!bus->immediate, "scratchpad does not set immediate");
  check(bus_read32(bus, 0x1F800000) == 0x12345678, "scratchpad write");

  generation = bus->code_generation;
  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  check(bus->code_generation == generation + 1,
        "mapping change bumps code generation");

  bus_set_ram_mirror_size(bus, BUS_RAM_MIRROR_SIZE);
  generation = bus->code_generation;
  u32 map_generation = bus->map_generation;
  bus_set_ram_mirror_size(bus, BUS_RAM_MIRROR_SIZE);
  check(bus->code_generation == generation &&
            bus->map_generation == map_generation,
        "same-value mirror write keeps generations");
  bus_set_bios_mirror(bus, false);
  check(bus->code_generation == generation &&
            bus->map_generation == map_generation,
        "same-value BIOS mirror write keeps generations");

  bus_set_bios_cycles(bus, 33);
  check(bus->code_generation == generation + 1 &&
            bus->map_generation == map_generation,
        "BIOS cycle change bumps code generation only");

  arena_destroy(arena);
}

static u32 run_one_instruction(Machine* machine, u32 pc, u32 instruction) {
  bus_write32(&machine->bus, pc, instruction);
  Cpu* cpu = &machine->cpu;
  cpu->pc = pc;
  cpu->next_pc = pc + 4;
  cpu->current_pc = pc;
  cpu->in_delay_slot = false;
  cpu->delay_next = false;
  cpu->pending_load.valid = false;
  cpu->previous_load.valid = false;
  cpu->exception_taken = false;
  return cpu_step(cpu, &machine->bus);
}

static void test_cpu_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Cpu* cpu = &machine->cpu;

  check(run_one_instruction(machine, 0x00100000, 0) == 1, "cached nop cycles");

  cpu->gpr[4] = 0x00100000;
  check(run_one_instruction(machine, 0x00100010, 0x8C820000) == 7,
        "ram load cycles");

  cpu->gpr[4] = 0x1F800000;
  check(run_one_instruction(machine, 0x00100010, 0x8C820000) == 1,
        "scratchpad load cycles");

  cpu->gpr[4] = 0x1F801070;
  check(run_one_instruction(machine, 0x00100010, 0x8C820000) == 5,
        "on-die load cycles");

  cpu->gpr[4] = 0x00100000;
  cpu->gpr[2] = 0x12345678;
  check(run_one_instruction(machine, 0x00100010, 0xAC820000) == 1,
        "store cycles");

  check(run_one_instruction(machine, 0xBFC00000, 0) == 27, "bios fetch cycles");

  arena_destroy(arena);
}

static void test_machine_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  machine->cpu.pc = 0x00100000;
  machine->cpu.next_pc = 0x00100004;
  machine->cpu.current_pc = 0x00100000;
  machine->gpu.frame_ready = false;

  u64 total = 0;
  u32 steps = 0;
  while (!machine->gpu.frame_ready && steps++ < 1'000'000) {
    total += machine_step(machine);
  }

  check(machine->gpu.frame_ready, "ntsc field completes");
  u64 expected =
      ((u64)GPU_NTSC_FIELD_LINES * (u64)GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u;
  check(total == expected, "machine cycles match the ntsc field");

  arena_destroy(arena);
}

static void setup_nop_loop(Machine* machine, u32 pc) {
  for (u32 i = 0; i < 64; i++) {
    bus_write32(&machine->bus, pc + i * 4, 0);
  }
  Cpu* cpu = &machine->cpu;
  cpu->pc = pc;
  cpu->next_pc = pc + 4;
  cpu->current_pc = pc;
  cpu->in_delay_slot = false;
  cpu->delay_next = false;
  cpu->pending_load.valid = false;
  cpu->previous_load.valid = false;
  cpu->exception_taken = false;
  machine->bus.immediate = false;
}

static void test_machine_watch() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(machine_watch_contains(machine, MACHINE_SIDELOAD_HOOK),
        "sideload watch present");
  check(machine_watch_contains(machine, 0xBFC000A0), "tty watch present");
  check(!machine_watch_contains(machine, 0x00100000), "unwatched address");

  iz count = machine->watch_count;
  check(machine_add_watch_pc(machine, 0x00100000), "add watch pc");
  check(machine_watch_contains(machine, 0x00100000), "added watch present");
  check(machine_add_watch_pc(machine, 0x00100000), "duplicate watch accepted");
  check(machine->watch_count == count + 1, "duplicate watch not stored twice");

  arena_destroy(arena);
}

static void test_machine_deadlines() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(gpu_next_scanline_cycles(&machine->gpu) ==
            (GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u,
        "gpu next event from a clean line");
  machine->gpu.line_accumulator = GPU_NTSC_LINE_HALF_CYCLES - 1;
  check(gpu_next_scanline_cycles(&machine->gpu) == 1,
        "gpu next event at line end");

  machine->spu.cycle_accum = 0;
  check(spu_next_sample_cycles(&machine->spu) == SPU_SAMPLE_CYCLES,
        "spu next sample");
  machine->spu.cycle_accum = 100;
  check(spu_next_sample_cycles(&machine->spu) == SPU_SAMPLE_CYCLES - 100,
        "spu next sample partial");

  check(dma_next_event_cycles(&machine->dma) == 0xFFFFFFFFu,
        "idle dma deadline");
  machine->dma.delay_active = true;
  machine->dma.delay_cycles = 5;
  check(dma_next_event_cycles(&machine->dma) == 5, "dma delay deadline");
  machine->dma.irq_pending = true;
  machine->dma.irq_delay = 3;
  check(dma_next_event_cycles(&machine->dma) == 3, "dma irq deadline wins");

  arena_destroy(arena);
}

static void test_machine_run_field() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine->gpu.frame_ready = false;

  u64 cycles = machine_run(machine, 4'000'000, true);
  u64 expected =
      ((u64)GPU_NTSC_FIELD_LINES * (u64)GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u;
  check(machine->gpu.frame_ready, "scheduled field completes");
  check(cycles >= expected - BLOCK_MAX_OPS &&
            cycles <= expected + BLOCK_MAX_OPS,
        "scheduled field cycles within one block");

  arena_destroy(arena);
}

static void test_machine_run_budget() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);

  u64 cycles = machine_run(machine, 1000, false);
  check(cycles >= 1000 && cycles <= 1000 + BLOCK_MAX_OPS,
        "scheduled cycle budget");

  arena_destroy(arena);
}

static void test_machine_run_spu() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);

  u64 cycles = machine_run(machine, SPU_SAMPLE_CYCLES, false);
  check(cycles >= SPU_SAMPLE_CYCLES &&
            cycles <= SPU_SAMPLE_CYCLES + (u32)BLOCK_MAX_OPS,
        "scheduled spu budget");
  check(machine->spu.cycle_accum == (u32)(cycles - SPU_SAMPLE_CYCLES),
        "scheduled spu sample boundary");

  arena_destroy(arena);
}

struct AudioFrameCounter {
  u32 frames;
};

static void count_audio_frames(void* ctx, s16 const*, u32 frame_count) {
  ((AudioFrameCounter*)ctx)->frames += frame_count;
}

static void test_machine_host_clock() {
  Arena* arena = arena_create(64 << 20);
  AudioFrameCounter counter{};
  SpuAudioSink sink{
      .push = count_audio_frames,
      .ctx = &counter,
  };

  MachineConfig config{
      .audio_sink = &sink,
  };
  Machine* machine = machine_create(arena, config);
  setup_nop_loop(machine, 0x00100000);

  u64 cycles = machine_run(machine, SPU_SAMPLE_CYCLES, false);
  spu_flush(&machine->spu);
  check(cycles >= SPU_SAMPLE_CYCLES, "cycle clock ran a sample");
  check(counter.frames == (u32)(cycles / SPU_SAMPLE_CYCLES),
        "cycle clock produced one frame per 768 cycles");
  check(machine->spu.cycle_accum == (u32)(cycles % SPU_SAMPLE_CYCLES),
        "cycle clock leaves the documented remainder");

  machine_set_spu_clock(machine, SpuClock::Host);
  counter.frames = 0;
  machine_run(machine, 4000, false);
  check(counter.frames == 0, "host clock produces nothing during a run");

  u64 before_sync = machine->cpu.cycles_total;
  machine_audio_sync(machine, 2205);
  check(counter.frames == 2205, "host clock produces the requested frames");
  check(machine->cpu.cycles_total == before_sync,
        "audio sync does not advance the cpu");
  check(machine->spu.stage_frames == 0, "audio sync flushes the stage");
  check(machine->spu.cycle_accum == 0, "host clock leaves no cycle remainder");

  arena_destroy(arena);
}

static void test_spu_idle_observable_events() {
  Arena* arena = arena_create(64 << 20);
  AudioFrameCounter counter{};
  SpuAudioSink sink{
      .push = count_audio_frames,
      .ctx = &counter,
  };
  Machine* machine = machine_create(arena, MachineConfig{.audio_sink = &sink});
  setup_nop_loop(machine, 0x00100000);

  check(spu_sample_idle(&machine->spu), "fresh SPU is idle");
  check(spu_next_observable_cycles(&machine->spu) ==
            SPU_SAMPLE_CYCLES +
                (SPU_IDLE_BATCH_FRAMES - 1u) * (u32)SPU_SAMPLE_CYCLES,
        "idle deadline spans one silent batch");

  MachineProfile profile{};
  machine->profile = &profile;
  u64 cycles = machine_run(machine, 3u * SPU_SAMPLE_CYCLES, false);
  spu_flush(&machine->spu);
  check(profile.service_spu == 0,
        "idle cycle clock skips per-sample scheduler services");
  check(counter.frames == (u32)(cycles / SPU_SAMPLE_CYCLES),
        "idle batching emits one silent frame per sample boundary");
  check(machine->spu.cycle_accum == (u32)(cycles % SPU_SAMPLE_CYCLES),
        "idle batching preserves the sample remainder");
  machine->profile = nullptr;

  // Any observable source keeps the exact 768-cycle deadline.
  spu_write(&machine->spu, SPU_OFFSET_NON0, 1, 2);
  check(!spu_sample_idle(&machine->spu), "noise mask disables idle batching");
  check(spu_next_observable_cycles(&machine->spu) ==
            spu_next_sample_cycles(&machine->spu),
        "noise keeps the exact sample deadline");
  spu_write(&machine->spu, SPU_OFFSET_NON0, 0, 2);

  machine->spu.transfer_busy = true;
  check(!spu_sample_idle(&machine->spu), "busy transfer disables batching");
  check((spu_read(&machine->spu, SPU_OFFSET_SPUSTAT, 2) & SPU_STAT_BUSY) != 0,
        "SPUSTAT reports a busy transfer");
  machine->spu.transfer_busy = false;

  spu_write(&machine->spu, SPU_OFFSET_FIFO, 0x1234, 2);
  check(!spu_sample_idle(&machine->spu), "queued FIFO data disables batching");
  check((spu_read(&machine->spu, SPU_OFFSET_SPUSTAT, 2) & SPU_STAT_BUSY) != 0,
        "SPUSTAT reports queued FIFO data busy");
  machine->spu.fifo_count = 0;

  machine->spu.control = 0;
  machine->spu.control_irq_enable = 1;
  machine->spu.irq = true;
  check(!spu_sample_idle(&machine->spu),
        "observable latched SPU IRQ disables batching");
  check((spu_read(&machine->spu, SPU_OFFSET_SPUSTAT, 2) & (1u << 6)) != 0,
        "SPUSTAT reports the latched SPU IRQ");
  machine->spu.irq = false;
  machine->spu.control = 0;

  // Key-on becomes pending, then active with an IRQ address hit. Key-off is
  // pending until the next sample; loop-end without repeat clears active and
  // leaves ENDX/ENVX readable before the SPU becomes idle again.
  machine->spu.ram[0x100] = 0;
  machine->spu.ram[0x101] = (u8)SPU_ADPCM_LOOP_END;
  for (u32 i = 2; i < 16; i++) {
    machine->spu.ram[0x100 + i] = 0x11;
  }
  spu_write(&machine->spu, 0, 0x3FFF, 2);      // VOLL
  spu_write(&machine->spu, 2, 0x3FFF, 2);      // VOLR
  spu_write(&machine->spu, 4, 0x3FFF, 2);      // PITCH
  spu_write(&machine->spu, 6, 0x100 / 8, 2);   // SSA
  spu_write(&machine->spu, 8, 0x000F, 2);      // ADSR1: fast attack, full sustain
  spu_write(&machine->spu, 10, 0x001F, 2);     // ADSR2: release never steps
  spu_write(&machine->spu, 0x180, 0x3FFF, 2);  // MVOLL
  spu_write(&machine->spu, 0x182, 0x3FFF, 2);  // MVOLR
  spu_write(&machine->spu, SPU_OFFSET_IRQA, 0x100 / 8, 2);
  spu_write(&machine->spu, SPU_OFFSET_SPUCNT, 0xC040, 2); // enable/unmute/IRQ
  spu_write(&machine->spu, SPU_OFFSET_KON0, 1, 2);

  check(!spu_sample_idle(&machine->spu), "pending key-on disables batching");
  check((machine->spu.pending_mask & 1u) != 0, "key-on is pending");
  check(spu_next_observable_cycles(&machine->spu) ==
            spu_next_sample_cycles(&machine->spu),
        "key-on keeps the exact sample deadline");

  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  check((machine->spu.pending_mask & 1u) == 0 &&
            (machine->spu.active_mask & 1u) != 0,
        "key-on activates the voice");
  check(machine->spu.irq, "IRQA reach latches the SPU IRQ");
  check((spu_read(&machine->spu, SPU_OFFSET_SPUSTAT, 2) & (1u << 6)) != 0,
        "SPUSTAT shows the IRQA-reached IRQ");
  check(spu_read(&machine->spu, 12, 2) ==
            machine->spu.voice[0].env_level,
        "ENVX reads the current voice envelope");

  spu_write(&machine->spu, SPU_OFFSET_KOF0, 1, 2);
  check((machine->spu.pending_mask & 1u) != 0, "key-off is pending");
  check(!spu_sample_idle(&machine->spu), "pending key-off disables batching");

  u32 guard = 0;
  while ((machine->spu.active_mask & 1u) != 0 && guard++ < 32) {
    spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  }
  check((machine->spu.active_mask & 1u) == 0,
        "loop-end without repeat ends the voice");
  check((spu_read(&machine->spu, SPU_OFFSET_ENDX0, 2) & 1u) != 0,
        "ENDX reports the ended voice");

  spu_write(&machine->spu, SPU_OFFSET_SPUCNT, 0xC000, 2);
  check(spu_sample_idle(&machine->spu),
        "SPU returns to idle after voice end and IRQ clear");

  arena_destroy(arena);

  // The machine's CD source predicate disables batching only while CD-DA or
  // XA actually has a frame source advancing.
  Arena* cd_arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  Machine* cd_machine =
      machine_create(cd_arena, MachineConfig{.disc = &disc});
  check(spu_sample_idle(&cd_machine->spu),
        "mounted but silent disc keeps the SPU idle");
  cd_machine->cdrom.playing = true;
  check(!spu_sample_idle(&cd_machine->spu),
        "CD-DA playback keeps exact SPU samples");
  cd_machine->cdrom.playing = false;
  cd_machine->cdrom.xa_active = true;
  check(!spu_sample_idle(&cd_machine->spu),
        "XA playback keeps exact SPU samples");
  cd_machine->cdrom.xa_active = false;
  check(spu_sample_idle(&cd_machine->spu),
        "idle disc restores SPU batching");
  arena_destroy(cd_arena);
}

struct AudioHash {
  u64 frames;
  u64 hash;
};

static void hash_audio_frame(void* ctx, s16 const* frames, u32 frame_count) {
  AudioHash* out = (AudioHash*)ctx;
  for (u32 i = 0; i < frame_count; i++) {
    out->hash = out->hash * 0x100000001B3ull ^ (u16)frames[i * 2];
    out->hash = out->hash * 0x100000001B3ull ^ (u16)frames[i * 2 + 1];
  }
  out->frames += frame_count;
}

static void configure_active_voice(Machine* machine) {
  mem_zero(machine->spu.ram + 0x100, 16);
  machine->spu.ram[0x101] = (u8)SPU_ADPCM_LOOP_END;
  for (u32 i = 2; i < 16; i++) {
    machine->spu.ram[0x100 + i] = 0x11;
  }
  setup_nop_loop(machine, 0x00100000);
  bus_write16(&machine->bus, SPU_BASE + 0, 0x3FFF);
  bus_write16(&machine->bus, SPU_BASE + 2, 0x3FFF);
  bus_write16(&machine->bus, SPU_BASE + 4, 0x1000);
  bus_write16(&machine->bus, SPU_BASE + 6, 0x100 / 8);
  bus_write16(&machine->bus, SPU_BASE + 8, 0x000F);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_MVOLL, 0x3FFF);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_MVOLR, 0x3FFF);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_IRQA, 0x100 / 8);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_SPUCNT, 0xC040);
  bus_write16(&machine->bus, SPU_BASE + SPU_OFFSET_KON0, 1);
  machine->bus.immediate = false;
}

static void test_machine_host_audio_spu_irq() {
  Arena* arena = arena_create(64 << 20);
  AudioFrameCounter counter{};
  SpuAudioSink sink{
      .push = count_audio_frames,
      .ctx = &counter,
  };
  Machine* machine = machine_create(arena, MachineConfig{.audio_sink = &sink});
  configure_active_voice(machine);
  machine_set_spu_clock(machine, SpuClock::Host);
  (void)machine_run(machine, 100, false);
  machine->irq_dirty = 0;
  machine->bus.immediate = false;

  machine_audio_sync(machine, 1);
  check(machine->spu.irq, "host-clock sample tick latches the IRQ address");
  check((machine->irq_dirty & MACHINE_IRQ_SPU) != 0,
        "host-clock audio sync marks the SPU IRQ source dirty");
  (void)machine_run(machine, 1, false);
  check((machine->interrupts.status & (1u << INTERRUPTS_IRQ_SPU)) != 0,
        "host-clock SPU IRQ reaches interrupt status");

  arena_destroy(arena);
}

static void test_spu_active_scheduled() {
  Arena* sched_arena = arena_create(64 << 20);
  Arena* precise_arena = arena_create(64 << 20);
  AudioHash sched_audio{};
  AudioHash precise_audio{};
  SpuAudioSink sched_sink{.push = hash_audio_frame, .ctx = &sched_audio};
  SpuAudioSink precise_sink{.push = hash_audio_frame, .ctx = &precise_audio};
  Machine* sched =
      machine_create(sched_arena, MachineConfig{.audio_sink = &sched_sink});
  Machine* precise = machine_create(precise_arena,
                                    MachineConfig{.audio_sink = &precise_sink});
  configure_active_voice(sched);
  configure_active_voice(precise);
  sched->scheduler_validate = true;

  constexpr u64 BUDGET = 40'000;
  MachineProfile profile{};
  sched->profile = &profile;
  machine_run(sched, BUDGET, false);
  u64 const target = sched->cpu.cycles_total;
  u32 guard = 0;
  while (precise->cpu.cycles_total < target && guard++ < 100'000) {
    machine_step(precise);
  }
  check(precise->cpu.cycles_total == target,
        "precise active-SPU reference reaches scheduled cycle");
  spu_flush(&sched->spu);
  spu_flush(&precise->spu);

  check(profile.service_spu > 0, "active SPU wakes on sample deadlines");
  check(sched_audio.frames == precise_audio.frames &&
            sched_audio.frames > 0,
        "active SPU scheduled frames match precise");
  check(sched_audio.hash == precise_audio.hash,
        "active SPU scheduled audio samples match precise");
  check(sched->spu.cycle_accum == precise->spu.cycle_accum,
        "active SPU scheduled remainder matches precise");
  check(sched->spu.active_mask == precise->spu.active_mask &&
            sched->spu.voice[0].endx == precise->spu.voice[0].endx,
        "active SPU voice state matches precise");
  check(sched->spu.voice[0].endx && precise->spu.voice[0].endx,
        "loop-end voice sets ENDX in both paths");
  check(spu_read(&sched->spu, SPU_OFFSET_ENDX0, 2) ==
            spu_read(&precise->spu, SPU_OFFSET_ENDX0, 2),
        "scheduled ENDX register matches precise");
  check(spu_read(&sched->spu, 12, 2) ==
            spu_read(&precise->spu, 12, 2),
        "scheduled ENVX register matches precise");
  check(spu_read(&sched->spu, SPU_OFFSET_SPUSTAT, 2) ==
            spu_read(&precise->spu, SPU_OFFSET_SPUSTAT, 2),
        "scheduled SPUSTAT matches precise");
  check(sched->interrupts.status == precise->interrupts.status,
        "scheduled SPU IRQ status matches precise");

  arena_destroy(sched_arena);
  arena_destroy(precise_arena);
}

static void test_machine_run_dma() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine->dma.delay_active = true;
  machine->dma.delay_cycles = 100;

  u64 cycles = machine_run(machine, 200, false);
  check(cycles >= 200 && cycles <= 200 + BLOCK_MAX_OPS, "scheduled dma budget");
  check(!machine->dma.delay_active, "scheduled dma deadline serviced");

  arena_destroy(arena);
}

static void test_machine_run_watch() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  check(machine_add_watch_pc(machine, 0x00100004),
        "watch the second instruction");

  u64 cycles = machine_run(machine, 100, false);
  check(machine->cpu.pc == 0x00100004, "scheduled run stops at watch pc");
  check(cycles == 1, "scheduled run stops before the watched instruction");

  arena_destroy(arena);
}

static void test_machine_run_immediate() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);

  machine->dma.control |= 1u << (DMA_CHANNEL_GPU * 4u + 3u);
  machine->dma.channel[DMA_CHANNEL_GPU].madr = 0;
  machine->dma.channel[DMA_CHANNEL_GPU].bcr = 1;
  bus_write32(&machine->bus, 0x1F801088, DMA_CHCR_START | DMA_CHCR_FORCE);
  check(machine->bus.immediate, "dma start sets immediate");

  machine_run(machine, 10, false);
  check((machine->dma.channel[DMA_CHANNEL_GPU].chcr &
         (DMA_CHCR_START | DMA_CHCR_FORCE)) == 0,
        "scheduled run services a dma start");
  check((machine->dma.pending_mask & (1u << DMA_CHANNEL_GPU)) == 0,
        "scheduled run clears dma pending");

  arena_destroy(arena);
}

static void reset_cpu_for_program(Machine* machine, u32 pc) {
  Cpu* cpu = &machine->cpu;
  cpu->pc = pc;
  cpu->next_pc = pc + 4;
  cpu->current_pc = pc;
  cpu->in_delay_slot = false;
  cpu->delay_next = false;
  cpu->pending_load = {};
  cpu->previous_load = {};
  cpu->exception_taken = false;
  cpu->cycles = 0;
  cpu->cycles_total = 0;
  cpu->muldiv_ready = 0;
  cpu->written_mask = 0;
  cpu->hi = 0;
  cpu->lo = 0;
  mem_zero(cpu->gpr, (iz)sizeof(cpu->gpr));
  mem_zero(cpu->cop0, (iz)sizeof(cpu->cop0));
  gte_reset(&cpu->gte);
  machine->bus.immediate = false;
}

static bool cpu_state_same(Cpu const* a, Cpu const* b) {
  return memcmp(a->gpr, b->gpr, sizeof(a->gpr)) == 0 && a->hi == b->hi &&
         a->lo == b->lo && a->pc == b->pc && a->next_pc == b->next_pc &&
         a->current_pc == b->current_pc && a->cycles_total == b->cycles_total &&
         a->muldiv_ready == b->muldiv_ready &&
         a->irq_pending == b->irq_pending &&
         a->pending_load.valid == b->pending_load.valid &&
         (!a->pending_load.valid ||
          (a->pending_load.reg == b->pending_load.reg &&
           a->pending_load.value == b->pending_load.value)) &&
         a->previous_load.valid == b->previous_load.valid &&
         a->in_delay_slot == b->in_delay_slot &&
         a->delay_next == b->delay_next &&
         a->branch_taken == b->branch_taken &&
         a->exception_taken == b->exception_taken &&
         memcmp(a->cop0, b->cop0, sizeof(a->cop0)) == 0;
}

static void check_cpu_same(Cpu const* a, Cpu const* b, char const* message) {
  if (cpu_state_same(a, b)) {
    return;
  }
  std::println(
      stderr,
      "FAIL: {} (pc {:08x}/{:08x} next {:08x}/{:08x} cur {:08x}/{:08x} "
      "cyc {}/{} taken {}/{} delay {}/{} in {}/{} exc {}/{} "
      "r8 {:08x}/{:08x} r9 {:08x}/{:08x} r31 {:08x}/{:08x})",
      message, a->pc, b->pc, a->next_pc, b->next_pc, a->current_pc,
      b->current_pc, a->cycles_total, b->cycles_total, a->branch_taken,
      b->branch_taken, a->delay_next, b->delay_next, a->in_delay_slot,
      b->in_delay_slot, a->exception_taken, b->exception_taken, a->gpr[8],
      b->gpr[8], a->gpr[9], b->gpr[9], a->gpr[31], b->gpr[31]);
  for (u32 i = 0; i < 32; i++) {
    if (a->gpr[i] != b->gpr[i]) {
      std::println(stderr, "  gpr{} {:08x}/{:08x}", i, a->gpr[i], b->gpr[i]);
    }
  }
  if (a->hi != b->hi || a->lo != b->lo) {
    std::println(stderr, "  hi/lo {:08x}:{:08x}/{:08x}:{:08x}", a->hi, a->lo,
                 b->hi, b->lo);
  }
  if (a->pending_load.valid || b->pending_load.valid) {
    std::println(stderr, "  pending {}/{}/{} vs {}/{}/{}",
                 a->pending_load.valid, a->pending_load.reg,
                 a->pending_load.value, b->pending_load.valid,
                 b->pending_load.reg, b->pending_load.value);
  }
  std::abort();
}

static void write_jump(Machine* machine, u32 at, u32 target) {
  bus_write32(&machine->bus, at, 0x08000000u | ((target >> 2) & 0x03FFFFFFu));
}

static void test_block_build() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  u32 pc = 0x00100000;

  bus_write32(bus, pc + 0, 0x24080003); // addiu t0, zero, 3
  bus_write32(bus, pc + 4, 0x24090004); // addiu t1, zero, 4
  bus_write32(bus, pc + 8, 0x01095021); // addu t2, t0, t1
  write_jump(machine, pc + 12, pc);
  bus_write32(bus, pc + 16, 0); // nop

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr, "block built");
  check(block->pc == pc, "block tag");
  check(block->generation == bus->code_generation, "block generation");
  check(block->count == 5, "block count includes branch and delay slot");
  check(block->ops[0].id == BlockOp::Addiu, "block addiu id");
  check(block->ops[0].rt == 8 && block->ops[0].aux == 3,
        "block addiu operands");
  check(block->ops[2].id == BlockOp::Addu, "block addu id");
  check(block->ops[2].rd == 10, "block addu destination");
  check(block->ops[3].id == BlockOp::J, "block jump id");
  check(block->ops[3].aux == pc, "block jump target");
  check((block->ops[4].flags & BLOCK_OP_DELAY_SLOT) != 0,
        "block delay slot flag");

  CachedBlock* bios_block =
      code_cache_lookup(cache, bus, 0xBFC00000u, nullptr, 0);
  check(bios_block != nullptr && bios_block->pc == 0xBFC00000u,
        "bios fetch is cached");

  u32 watch_pc = 0x00100080;
  bus_write32(bus, watch_pc + 0, 0x24080003);
  bus_write32(bus, watch_pc + 4, 0x24090004);
  u32 watch = watch_pc + 4;
  block = code_cache_lookup(cache, bus, watch_pc, &watch, 1);
  check(block != nullptr && block->count == 1, "watch pc stops the block");

  u32 long_pc = 0x00100400;
  for (u32 i = 0; i + 1 < BLOCK_MAX_OPS; i++) {
    bus_write32(bus, long_pc + i * 4, 0);
  }
  u32 limit_branch = long_pc + (BLOCK_MAX_OPS - 1) * 4;
  bus_write32(bus, limit_branch,
              0x10000001); // branch with no room for its slot
  bus_write32(bus, limit_branch + 4, 0);
  block = code_cache_lookup(cache, bus, long_pc, nullptr, 0);
  check(block != nullptr && block->count == BLOCK_MAX_OPS - 1,
        "branch at the op limit is not included");

  u32 sr_pc = 0x00100480;
  bus_write32(bus, sr_pc + 0, 0x40886000); // mtc0 t0, SR
  bus_write32(bus, sr_pc + 4, 0x24080001); // addiu
  block = code_cache_lookup(cache, bus, sr_pc, nullptr, 0);
  check(block != nullptr && block->count == 1, "cop0 sr write ends the block");
  check((block->flags & BLOCK_FLAG_WRITES_SR) != 0,
        "cop0 sr write marks the block");

  u32 rfe_pc = 0x001004C0;
  bus_write32(bus, rfe_pc + 0, 0x42000010); // rfe
  bus_write32(bus, rfe_pc + 4, 0x24080001); // addiu
  block = code_cache_lookup(cache, bus, rfe_pc, nullptr, 0);
  check(block != nullptr && block->count == 1, "rfe ends the block");
  check((block->flags & BLOCK_FLAG_WRITES_SR) != 0, "rfe marks the block");

  arena_destroy(arena);
}

static void test_block_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100000;
  bus_write32(bus, pc + 0, 0x24080003);  // addiu t0, zero, 3
  bus_write32(bus, pc + 4, 0x24090004);  // addiu t1, zero, 4
  bus_write32(bus, pc + 8, 0x01095021);  // addu t2, t0, t1
  bus_write32(bus, pc + 12, 0x000A5880); // sll t3, t2, 2
  write_jump(machine, pc + 16, pc);
  bus_write32(bus, pc + 20, 0); // nop

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 6, "differential block built");

  reset_cpu_for_program(machine, pc);
  u32 cycles = cpu_run_block(&machine->cpu, bus, block);
  Cpu block_cpu = machine->cpu;

  reset_cpu_for_program(machine, pc);
  while (machine->cpu.cycles_total < cycles) {
    cpu_step(&machine->cpu, bus);
  }
  check_cpu_same(&block_cpu, &machine->cpu, "alu block matches single-step");

  u32 load_pc = 0x00100100;
  bus_write32(bus, 0x00100080, 0xDEADBEEFu);
  bus_write32(bus, load_pc + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, load_pc + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, load_pc + 8, 0x01085021); // addu t2, t0, t0 (reads t0)
  write_jump(machine, load_pc + 12, load_pc);
  bus_write32(bus, load_pc + 16, 0); // nop

  block = code_cache_lookup(cache, bus, load_pc, nullptr, 0);
  check(block != nullptr && block->count == 5, "load-delay block built");

  reset_cpu_for_program(machine, load_pc);
  cycles = cpu_run_block(&machine->cpu, bus, block);
  Cpu load_block_cpu = machine->cpu;
  check(machine->cpu.gpr[8] == 0xDEADBEEFu, "load-delay value commits");
  check(machine->cpu.gpr[10] == 0, "load-delay successor sees the old value");

  reset_cpu_for_program(machine, load_pc);
  while (machine->cpu.cycles_total < cycles) {
    cpu_step(&machine->cpu, bus);
  }
  check_cpu_same(&load_block_cpu, &machine->cpu,
                 "load-delay block matches single-step");

  arena_destroy(arena);
}

struct MemoryOpCase {
  char const* name;
  u32 opcode;
  u32 width;
  bool load;
};

struct MemorySpaceCase {
  char const* name;
  u32 addr;
};

static u32 encode_i(u32 opcode, u32 rs, u32 rt, u32 imm) {
  return (opcode << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFFu);
}

static u32 encode_r(u32 rs, u32 rt, u32 rd, u32 sa, u32 funct) {
  return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | funct;
}

static u32 encode_j(u32 opcode, u32 target) {
  return (opcode << 26) | ((target >> 2) & 0x03FFFFFFu);
}

static void check_memory_case(bool condition, MemoryOpCase const& op,
                              MemorySpaceCase const& space, bool misaligned,
                              char const* what) {
  if (!condition) {
    std::println(stderr, "FAIL: {} {} {} ({})", op.name, space.name,
                 misaligned ? "misaligned" : "aligned", what);
    std::abort();
  }
}

// Every width/sign class at aligned and misaligned addresses in RAM, BIOS,
// scratchpad, and I/O. The block runner and cpu_step execute the same two-op
// prefix and must agree on the value, fault state, and cycles.
static void test_block_memory_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  MemoryOpCase ops[] = {
      {"lb", 0x20u, 1u, true},  {"lbu", 0x24u, 1u, true},
      {"lh", 0x21u, 2u, true},  {"lhu", 0x25u, 2u, true},
      {"lw", 0x23u, 4u, true},  {"sb", 0x28u, 1u, false},
      {"sh", 0x29u, 2u, false}, {"sw", 0x2Bu, 4u, false},
  };
  MemorySpaceCase spaces[] = {
      {"ram", 0x00100080u},
      {"bios", 0xBFC00000u},
      {"scratch", 0x1F800100u},
      {"device", 0x1F8010F0u},
  };
  u32 const data = 0x5AA5C33Cu;
  u32 case_index = 0;

  for (MemoryOpCase const& op : ops) {
    for (MemorySpaceCase const& space : spaces) {
      for (u32 pass = 0; pass < 2; pass++) {
        bool misaligned = pass != 0;
        u32 pad = misaligned ? (op.width == 4u ? 2u : 1u) : 0u;
        u32 addr = space.addr + pad;
        u32 aligned = addr & ~3u;
        u32 pc = 0x00110000u + case_index * 0x20u;
        case_index++;

        u32 original = bus_read32(bus, aligned);
        bus_write32(bus, aligned, 0xA1B2C3D4u);

        bus_write32(bus, pc + 0, encode_i(op.opcode, 9, 8, addr & 0xFFFFu));
        bus_write32(bus, pc + 4, 0); // nop
        bus_write32(bus, pc + 8, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
        bus_write32(bus, pc + 12, 0); // delay slot

        CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
        check(block != nullptr && block->count >= 2,
              "memory differential block built");
        CachedBlock partial = *block;
        partial.count = 2;

        reset_cpu_for_program(machine, pc);
        machine->cpu.gpr[9] = addr & 0xFFFF0000u;
        machine->cpu.gpr[8] = data;
        bus->fault = false;
        u32 block_cycles = cpu_run_block(&machine->cpu, bus, &partial);
        Cpu block_cpu = machine->cpu;
        bool block_fault = bus->fault;
        bool block_immediate = bus->immediate;
        u32 block_value = bus_read32(bus, aligned);

        bus_write32(bus, aligned, 0xA1B2C3D4u);
        reset_cpu_for_program(machine, pc);
        machine->cpu.gpr[9] = addr & 0xFFFF0000u;
        machine->cpu.gpr[8] = data;
        bus->fault = false;
        u32 steps = block_cpu.current_pc == pc + 4u ? 2u : 1u;
        for (u32 i = 0; i < steps; i++) {
          cpu_step(&machine->cpu, bus);
        }

        check_memory_case(cpu_state_same(&block_cpu, &machine->cpu), op, space,
                          misaligned, "state");
        check_memory_case(block_cycles == machine->cpu.cycles_total, op, space,
                          misaligned, "cycles");
        check_memory_case(block_cpu.cycles == machine->cpu.cycles, op, space,
                          misaligned, "step cycles");
        check_memory_case(block_fault == bus->fault, op, space, misaligned,
                          "fault");
        check_memory_case(block_immediate == bus->immediate, op, space,
                          misaligned, "immediate");
        check_memory_case(block_value == bus_read32(bus, aligned), op, space,
                          misaligned, "memory value");

        bus_write32(bus, aligned, original);
      }
    }
  }

  arena_destroy(arena);
}

enum OpcodeKind : u8 {
  OpcodeNormal,
  OpcodeJump,
  OpcodeJal,
};

enum OpcodeSetup : u8 {
  SetupNone,
  SetupAddOverflow,
  SetupSubOverflow,
  SetupDeviceBase,
};

struct OpcodeCase {
  char const* name;
  u32 inst;
  OpcodeKind kind;
  OpcodeSetup setup;
};

static void setup_opcode_cpu(Machine* machine, u32 pc, OpcodeSetup setup) {
  reset_cpu_for_program(machine, pc);
  for (u32 i = 1; i < 32; i++) {
    machine->cpu.gpr[i] = 0x00000100u + i * 0x10u;
  }
  machine->cpu.gpr[8] = 7;
  machine->cpu.gpr[9] = 0x00100000u;
  machine->cpu.cop0[COP0_SR] = SR_CU0 | SR_CU1 | SR_CU2 | SR_CU3;
  if (setup == SetupAddOverflow) {
    machine->cpu.gpr[8] = 0x7FFFFFFFu;
    machine->cpu.gpr[9] = 1;
  } else if (setup == SetupSubOverflow) {
    machine->cpu.gpr[8] = 0x80000000u;
    machine->cpu.gpr[9] = 1;
  } else if (setup == SetupDeviceBase) {
    machine->cpu.gpr[9] = 0x1F801000u;
  }
  machine->bus.fault = false;
}

static void check_opcode_case(bool condition, char const* name,
                              char const* what) {
  if (!condition) {
    std::println(stderr, "FAIL: {} ({})", name, what);
    std::abort();
  }
}

// Every cached BlockOp gets the same two-op prefix: the op under test and a
// nop. Branches and jumps exercise their delay slot; faults stop the block
// after one op. The full architectural snapshot, cycle count, and store value
// must match single-step execution.
static void test_block_opcode_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  OpcodeCase const cases[] = {
      {"illegal", 0xFFFFFFFFu, OpcodeNormal, SetupNone},
      {"nop", 0x00000000u, OpcodeNormal, SetupNone},
      {"sll", encode_r(0, 9, 8, 2, 0x00), OpcodeNormal, SetupNone},
      {"srl", encode_r(0, 9, 8, 2, 0x02), OpcodeNormal, SetupNone},
      {"sra", encode_r(0, 9, 8, 2, 0x03), OpcodeNormal, SetupNone},
      {"sllv", encode_r(9, 8, 10, 0, 0x04), OpcodeNormal, SetupNone},
      {"srlv", encode_r(9, 8, 10, 0, 0x06), OpcodeNormal, SetupNone},
      {"srav", encode_r(9, 8, 10, 0, 0x07), OpcodeNormal, SetupNone},
      {"jr", encode_r(9, 0, 0, 0, 0x08), OpcodeNormal, SetupNone},
      {"jalr", encode_r(9, 0, 31, 0, 0x09), OpcodeNormal, SetupNone},
      {"syscall", encode_r(0, 0, 0, 0, 0x0C), OpcodeNormal, SetupNone},
      {"break", encode_r(0, 0, 0, 0, 0x0D), OpcodeNormal, SetupNone},
      {"mfhi", encode_r(0, 0, 8, 0, 0x10), OpcodeNormal, SetupNone},
      {"mthi", encode_r(8, 0, 0, 0, 0x11), OpcodeNormal, SetupNone},
      {"mflo", encode_r(0, 0, 8, 0, 0x12), OpcodeNormal, SetupNone},
      {"mtlo", encode_r(8, 0, 0, 0, 0x13), OpcodeNormal, SetupNone},
      {"mult", encode_r(8, 9, 0, 0, 0x18), OpcodeNormal, SetupNone},
      {"multu", encode_r(8, 9, 0, 0, 0x19), OpcodeNormal, SetupNone},
      {"div", encode_r(8, 9, 0, 0, 0x1A), OpcodeNormal, SetupNone},
      {"divu", encode_r(8, 9, 0, 0, 0x1B), OpcodeNormal, SetupNone},
      {"add", encode_r(8, 9, 10, 0, 0x20), OpcodeNormal, SetupNone},
      {"addu", encode_r(8, 9, 10, 0, 0x21), OpcodeNormal, SetupNone},
      {"addu-r0", encode_r(8, 9, 0, 0, 0x21), OpcodeNormal, SetupNone},
      {"sub", encode_r(8, 9, 10, 0, 0x22), OpcodeNormal, SetupNone},
      {"subu", encode_r(8, 9, 10, 0, 0x23), OpcodeNormal, SetupNone},
      {"and", encode_r(8, 9, 10, 0, 0x24), OpcodeNormal, SetupNone},
      {"or", encode_r(8, 9, 10, 0, 0x25), OpcodeNormal, SetupNone},
      {"xor", encode_r(8, 9, 10, 0, 0x26), OpcodeNormal, SetupNone},
      {"nor", encode_r(8, 9, 10, 0, 0x27), OpcodeNormal, SetupNone},
      {"slt", encode_r(8, 9, 10, 0, 0x2A), OpcodeNormal, SetupNone},
      {"sltu", encode_r(8, 9, 10, 0, 0x2B), OpcodeNormal, SetupNone},
      {"regimm", encode_i(0x01, 8, 0x10, 1), OpcodeNormal, SetupNone},
      {"j", 0, OpcodeJump, SetupNone},
      {"jal", 0, OpcodeJal, SetupNone},
      {"beq", encode_i(0x04, 8, 9, 1), OpcodeNormal, SetupNone},
      {"bne", encode_i(0x05, 8, 9, 1), OpcodeNormal, SetupNone},
      {"blez", encode_i(0x06, 8, 0, 1), OpcodeNormal, SetupNone},
      {"bgtz", encode_i(0x07, 8, 0, 1), OpcodeNormal, SetupNone},
      {"addi-overflow", encode_i(0x08, 8, 10, 1), OpcodeNormal,
       SetupAddOverflow},
      {"addiu", encode_i(0x09, 8, 10, 1), OpcodeNormal, SetupNone},
      {"slti", encode_i(0x0A, 8, 10, 1), OpcodeNormal, SetupNone},
      {"sltiu", encode_i(0x0B, 8, 10, 1), OpcodeNormal, SetupNone},
      {"andi", encode_i(0x0C, 8, 10, 0x0F), OpcodeNormal, SetupNone},
      {"ori", encode_i(0x0D, 8, 10, 0x0F), OpcodeNormal, SetupNone},
      {"xori", encode_i(0x0E, 8, 10, 0x0F), OpcodeNormal, SetupNone},
      {"lui", encode_i(0x0F, 0, 8, 0x1234), OpcodeNormal, SetupNone},
      {"cop0", 0x40086000u, OpcodeNormal, SetupNone},
      {"cop1", 0x44080000u, OpcodeNormal, SetupNone},
      {"cop2", 0x48080000u, OpcodeNormal, SetupNone},
      {"cop3", 0x4C080000u, OpcodeNormal, SetupNone},
      {"bc2", encode_i(0x12, 8, 0, 1), OpcodeNormal, SetupNone},
      {"lb", encode_i(0x20, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lh", encode_i(0x21, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwl", encode_i(0x22, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lw", encode_i(0x23, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lbu", encode_i(0x24, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lhu", encode_i(0x25, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwr", encode_i(0x26, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"sb", encode_i(0x28, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"sh", encode_i(0x29, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swl", encode_i(0x2A, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"sw", encode_i(0x2B, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"sw-device", encode_i(0x2B, 9, 8, 0xF0), OpcodeNormal, SetupDeviceBase},
      {"swr", encode_i(0x2E, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwc0", encode_i(0x30, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwc1", encode_i(0x31, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwc2", encode_i(0x32, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwc3", encode_i(0x33, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swc0", encode_i(0x38, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swc1", encode_i(0x39, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swc2", encode_i(0x3A, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swc3", encode_i(0x3B, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"add-overflow", encode_r(8, 9, 10, 0, 0x20), OpcodeNormal,
       SetupAddOverflow},
      {"sub-overflow", encode_r(8, 9, 10, 0, 0x22), OpcodeNormal,
       SetupSubOverflow},
  };

  u32 case_index = 0;
  for (OpcodeCase const& op : cases) {
    u32 pc = 0x00120000u + case_index * 0x40u;
    u32 target = pc + 0x200u;
    case_index++;

    u32 inst = op.inst;
    if (op.kind == OpcodeJump) {
      inst = encode_j(0x02, target);
    } else if (op.kind == OpcodeJal) {
      inst = encode_j(0x03, target);
    }

    for (u32 word = 0; word < 8; word++) {
      bus_write32(bus, pc + word * 4, 0);
    }
    bus_write32(bus, pc, inst);

    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "opcode differential block built");
    CachedBlock partial = *block;
    if (partial.count > 2) {
      partial.count = 2;
    }

    bus_write32(bus, 0x00100080, 0xA1B2C3D4u);
    setup_opcode_cpu(machine, pc, op.setup);
    u32 block_cycles = cpu_run_block(&machine->cpu, bus, &partial);
    Cpu block_cpu = machine->cpu;
    bool block_fault = bus->fault;
    bool block_immediate = bus->immediate;
    u32 block_memory = bus_read32(bus, 0x00100080);

    bus_write32(bus, 0x00100080, 0xA1B2C3D4u);
    setup_opcode_cpu(machine, pc, op.setup);
    u32 steps = block_cpu.current_pc == pc + 4u ? 2u : 1u;
    for (u32 step = 0; step < steps; step++) {
      cpu_step(&machine->cpu, bus);
    }

    check_opcode_case(cpu_state_same(&block_cpu, &machine->cpu), op.name,
                      "state");
    check_opcode_case(block_cycles == machine->cpu.cycles_total, op.name,
                      "cycles");
    check_opcode_case(block_cpu.cycles == machine->cpu.cycles, op.name,
                      "step cycles");
    // `written_mask` is per-instruction bookkeeping, not architectural
    // state: the block path commits a load at the end of its immediate
    // delay slot, while single-step commits it at the start of the next
    // step, so the transient mask legitimately differs.
    check_opcode_case(block_cpu.branch_taken == machine->cpu.branch_taken,
                      op.name, "branch taken");
    check_opcode_case(block_cpu.muldiv_ready == machine->cpu.muldiv_ready,
                      op.name, "muldiv ready");
    check_opcode_case(block_cpu.previous_load.valid ==
                          machine->cpu.previous_load.valid,
                      op.name, "previous load valid");
    check_opcode_case(block_fault == bus->fault, op.name, "fault");
    check_opcode_case(block_immediate == bus->immediate, op.name, "immediate");
    check_opcode_case(block_memory == bus_read32(bus, 0x00100080), op.name,
                      "memory value");
  }

  arena_destroy(arena);
}

#if SLOP_ENABLE_JIT
static void check_jit_block(Machine* machine, CachedBlock* block, u32 pc,
                            char const* label) {
  CodeCache* cache = &machine->cache;
  if (cache->jit == nullptr) {
    cache->jit = jit_create(machine->persistent);
  }
  check(cache->jit != nullptr, label);

  void* entry = cache->jit->compile(cache->jit->ctx, &machine->bus, block);
  check(entry != nullptr, label);

  reset_cpu_for_program(machine, pc);
  if (cache->jit->bind != nullptr) {
    cache->jit->bind(cache->jit->ctx, &machine->bus);
  }
  u32 jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
      &machine->cpu, &machine->bus, nullptr, 0);
  if (cache->jit->unbind != nullptr) {
    cache->jit->unbind(cache->jit->ctx);
  }
  Cpu jit_cpu = machine->cpu;

  // A slow or faulting access ends the compiled block. Compare against the
  // interpreter over the same op prefix.
  u32 partial_count = block->count;
  if (jit_cpu.current_pc >= block->pc &&
      jit_cpu.current_pc < block->pc + 4u * (u32)block->count) {
    partial_count = (jit_cpu.current_pc - block->pc) / 4u + 1u;
  }
  CachedBlock partial = *block;
  partial.count = (u8)partial_count;

  reset_cpu_for_program(machine, pc);
  u32 block_cycles = cpu_run_block(&machine->cpu, &machine->bus, &partial);
  check_cpu_same(&jit_cpu, &machine->cpu, label);
  check(jit_cycles == block_cycles, label);
}

static void test_jit_branch_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  // Taken bne.
  u32 pc = 0x00100300;
  bus_write32(bus, pc + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, pc + 4, 0x15090002); // bne t0, t1, +2
  bus_write32(bus, pc + 8, 0);          // delay slot
  bus_write32(bus, pc + 12, 0);         // target
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit taken bne block built");
  check_jit_block(machine, block, pc, "jit taken bne matches");

  // Not-taken bne.
  u32 nt = 0x00100340;
  bus_write32(bus, nt + 0, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, nt + 4, 0x15090002); // bne t0, t1, +2
  bus_write32(bus, nt + 8, 0);
  bus_write32(bus, nt + 12, 0);
  block = code_cache_lookup(cache, bus, nt, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit not-taken bne block built");
  check_jit_block(machine, block, nt, "jit not-taken bne matches");

  // jal writes the link and takes the target.
  u32 jal = 0x00100380;
  u32 jal_target = 0x001003C0;
  bus_write32(bus, jal + 0, 0x0C000000u | ((jal_target >> 2) & 0x03FFFFFFu));
  bus_write32(bus, jal + 4, 0);
  block = code_cache_lookup(cache, bus, jal, nullptr, 0);
  check(block != nullptr && block->count == 2, "jit jal block built");
  check_jit_block(machine, block, jal, "jit jal matches");

  // bltzal links whether or not the branch is taken.
  u32 bltzal = 0x00100400;
  u32 bltzal_target = 0x00100440;
  bus_write32(bus, bltzal + 0, 0x2408FFFF); // addiu t0, zero, -1
  u32 offset = ((bltzal_target - (bltzal + 4)) >> 2) & 0xFFFFu;
  bus_write32(bus, bltzal + 4, 0x05100000u | offset); // bltzal t0, target
  bus_write32(bus, bltzal + 8, 0);
  block = code_cache_lookup(cache, bus, bltzal, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit bltzal block built");
  check_jit_block(machine, block, bltzal, "jit bltzal matches");

  // beq taken and not taken.
  u32 beq = 0x00100480;
  bus_write32(bus, beq + 0, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, beq + 4, 0x11090002); // beq t0, t1, +2
  bus_write32(bus, beq + 8, 0);
  bus_write32(bus, beq + 12, 0);
  block = code_cache_lookup(cache, bus, beq, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit taken beq block built");
  check_jit_block(machine, block, beq, "jit taken beq matches");

  u32 beq_nt = 0x001004C0;
  bus_write32(bus, beq_nt + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, beq_nt + 4, 0x11090002); // beq t0, t1, +2
  bus_write32(bus, beq_nt + 8, 0);
  bus_write32(bus, beq_nt + 12, 0);
  block = code_cache_lookup(cache, bus, beq_nt, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit not-taken beq block built");
  check_jit_block(machine, block, beq_nt, "jit not-taken beq matches");

  // blez and bgtz.
  u32 blez = 0x00100500;
  bus_write32(bus, blez + 0, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, blez + 4, 0x19000002); // blez t0, +2
  bus_write32(bus, blez + 8, 0);
  bus_write32(bus, blez + 12, 0);
  block = code_cache_lookup(cache, bus, blez, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit blez block built");
  check_jit_block(machine, block, blez, "jit blez matches");

  u32 bgtz = 0x00100540;
  bus_write32(bus, bgtz + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, bgtz + 4, 0x1D000002); // bgtz t0, +2
  bus_write32(bus, bgtz + 8, 0);
  bus_write32(bus, bgtz + 12, 0);
  block = code_cache_lookup(cache, bus, bgtz, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit bgtz block built");
  check_jit_block(machine, block, bgtz, "jit bgtz matches");

  // jalr must read its target before writing the link, even when rd == rs.
  u32 jalr = 0x00100580;
  bus_write32(bus, jalr + 0, 0x3C080010); // lui t0, 0x0010
  bus_write32(bus, jalr + 4, 0x350804C0); // ori t0, t0, 0x04C0
  bus_write32(bus, jalr + 8, 0x01004009); // jalr t0, t0
  bus_write32(bus, jalr + 12, 0);         // delay slot
  block = code_cache_lookup(cache, bus, jalr, nullptr, 0);
  check(block != nullptr && block->count == 4, "jit jalr block built");
  check_jit_block(machine, block, jalr, "jit jalr matches");

  arena_destroy(arena);
}

static void test_jit_r0_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100600;
  bus_write32(bus, pc + 0, 0x24080003);  // addiu t0, zero, 3
  bus_write32(bus, pc + 4, 0x01000021);  // addu zero, t0, t0
  bus_write32(bus, pc + 8, 0x3C001234);  // lui zero, 0x1234
  bus_write32(bus, pc + 12, 0x00080080); // sll zero, t0, 2
  write_jump(machine, pc + 16, pc);
  bus_write32(bus, pc + 20, 0);

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 6, "jit r0 block built");
  check_jit_block(machine, block, pc, "jit r0 block matches");
  check(machine->cpu.gpr[0] == 0, "r0 remains zero after JIT execution");

  arena_destroy(arena);
}

static void test_jit_hot_threshold() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100B00;
  write_jump(machine, pc, pc);
  bus_write32(bus, pc + 4, 0);
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 2, "hot threshold block built");
  check(block->jit_state == JitState::None, "hot threshold block starts cold");

  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "hot threshold backend created");

  reset_cpu_for_program(machine, pc);
  CpuWatch watch{};
  cpu_run_until(&machine->cpu, bus, cache, 200, watch);
  check(block->hot == 1, "hot threshold increments once on first entry");
  check(block->jit_state == JitState::Compiled,
        "hot threshold block compiles on first entry");
  check(block->jit_entry != nullptr, "hot threshold block has an entry");

  arena_destroy(arena);
}

static void test_jit_generation_flush() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100B40;
  write_jump(machine, pc, pc);
  bus_write32(bus, pc + 4, 0);
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 2, "generation flush block built");

  cache->jit = jit_create(machine->persistent);
  u64 const hot_budget = (u64)BLOCK_JIT_HOT_THRESHOLD * 4u + 20u;
  reset_cpu_for_program(machine, pc);
  cpu_run_until(&machine->cpu, bus, cache, hot_budget, {});
  check(block->jit_state == JitState::Compiled,
        "generation flush block compiled");

  // A pure guest flush with unchanged words keeps the compiled block and its
  // patched callsites.
  bus->code_generation++;
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry != nullptr, "pure flush keeps the JIT entry");
  check(block->jit_state == JitState::Compiled,
        "pure flush keeps the JIT state");

  // Changed instruction words force a rebuild and discard the compiled code.
  bus_write32(bus, pc + 4, 0x24080001); // addiu t0, zero, 1
  bus->code_generation++;
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry == nullptr, "changed words clear the JIT entry");
  check(block->jit_state == JitState::None,
        "changed words reset the JIT state");

  // A mapping change discards compiled code even when the words are unchanged.
  cpu_run_until(&machine->cpu, bus, cache,
                machine->cpu.cycles_total + hot_budget, {});
  check(block->jit_state == JitState::Compiled,
        "block recompiles after the change");
  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry == nullptr, "mapping change clears the JIT entry");
  check(block->jit_state == JitState::None,
        "mapping change resets the JIT state");

  machine_reset(machine);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry == nullptr, "reset clears the JIT entry");
  check(block->jit_state == JitState::None, "reset resets the JIT state");

  arena_destroy(arena);
}

static void test_debugger_write_invalidates_jit() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  DebugServer* server =
      debug_server_create(arena, machine, DebugServerConfig{});

  u32 pc = 0x00100E00;
  bus_write32(bus, pc + 0, 0x24080003); // addiu t0, zero, 3
  write_jump(machine, pc + 4, pc);
  bus_write32(bus, pc + 8, 0); // delay-slot nop
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 3, "debugger write block built");

  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "debugger write JIT created");
  reset_cpu_for_program(machine, pc);
  cpu_run_until(
      &machine->cpu, bus, cache,
      machine->cpu.cycles_total + (u64)BLOCK_JIT_HOT_THRESHOLD * 4u + 20u, {});
  check(block->jit_state == JitState::Compiled,
        "debugger write block compiled first");
  check(machine->cpu.gpr[8] == 3, "original words execute before the patch");

  // Patch the first instruction through the debug write path, addiu t0, 7.
  u8 patched[4] = {0x07, 0x00, 0x08, 0x24};
  u32 generation = bus->code_generation;
  check(debug_server_write_memory(server, pc, 4, patched),
        "debugger write succeeds");
  check(bus->code_generation == generation + 1,
        "debugger write bumps code generation");

  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry == nullptr,
        "patched words discard the compiled block");

  reset_cpu_for_program(machine, pc);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total + 200, {});
  check(machine->cpu.gpr[8] == 7,
        "patched words execute after scheduled resume");

  arena_destroy(arena);
}

static void test_jit_span_reclaim_churn() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  // Two loop blocks hashing to the same cache slot under the multiplicative
  // slot hash.
  u32 pc_a = 0x00100000;
  bus_write32(bus, pc_a + 0, 0x25080001); // addiu t0, t0, 1
  write_jump(machine, pc_a + 4, pc_a);
  bus_write32(bus, pc_a + 8, 0); // delay-slot nop

  u32 pc_b = 0x00105584;
  bus_write32(bus, pc_b + 0, 0x3C091F80); // lui t1, 0x1F80
  bus_write32(bus, pc_b + 4, 0x35291070); // ori t1, t1, 0x1070
  bus_write32(bus, pc_b + 8,
              0x8D280000); // lw t0, 0(t1) -- I_STAT, patches once
  write_jump(machine, pc_b + 12, pc_b);
  bus_write32(bus, pc_b + 16, 0); // delay-slot nop

  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "span churn JIT created");

  for (int round = 0; round < 24; round++) {
    u32 pc = (round % 2 == 0) ? pc_a : pc_b;
    reset_cpu_for_program(machine, pc);
    cpu_run_until(&machine->cpu, bus, cache,
                  machine->cpu.cycles_total +
                      (u64)BLOCK_JIT_HOT_THRESHOLD * 16u + 100u,
                  {});
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr && block->pc == pc,
          "churn block resident after eviction rounds");
    check(block->jit_entry != nullptr,
          "churn block still compiles after evictions");
  }
  check(jit_compile_count(cache->jit) >= 2 &&
            jit_compile_count(cache->jit) <= 4,
        "loop blocks stay compiled across entries without churn");
  if (bus->fastmem_base != nullptr) {
    check(jit_patch_count(cache->jit) > 0,
          "patched callsite survives reclaim cycles");
  }

  arena_destroy(arena);
}

static void test_jit_fastmem_patch() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  if (bus->fastmem_base != nullptr) {
    if (cache->jit == nullptr) {
      cache->jit = jit_create(machine->persistent);
    }
    check(cache->jit != nullptr, "fastmem patch JIT created");

    // A dynamic load from I_STAT lands in a guard page on the first run.
    u32 pc = 0x00100D00;
    bus_write32(bus, pc + 0, 0x3C081F80); // lui t0, 0x1F80
    bus_write32(bus, pc + 4, 0x35081070); // ori t0, t0, 0x1070
    bus_write32(bus, pc + 8, 0x8D090000); // lw t1, 0(t0)
    bus_write32(bus, pc + 12, 0);
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "fastmem patch block built");
    void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(entry != nullptr, "fastmem patch block compiled");
    block->jit_entry = entry;
    block->jit_state = JitState::Compiled;

    u64 patches = jit_patch_count(cache->jit);
    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    u32 first_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    Cpu first_cpu = machine->cpu;
    check(jit_patch_count(cache->jit) == patches + 1,
          "first I/O fault patches once");

    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    u32 second_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    check(jit_patch_count(cache->jit) == patches + 1,
          "patched I/O callsite does not fault again");
    check(second_cycles == first_cycles, "patched I/O cycles stay stable");
    check_cpu_same(&first_cpu, &machine->cpu, "patched I/O state stays stable");

    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    u64 start_cycles = machine->cpu.cycles_total;
    cpu_run_block(&machine->cpu, bus, block);
    check_cpu_same(&first_cpu, &machine->cpu,
                   "patched I/O matches the interpreter");
    check(first_cycles == (u32)(machine->cpu.cycles_total - start_cycles),
          "patched I/O cycles match the interpreter");

    // A pure flush with unchanged words keeps the compiled block and its
    // patched callsite; changed words drop the compiled code.
    bus->code_generation++;
    CachedBlock* same = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(same == block, "pure flush reuses the block");
    check(block->jit_entry == entry, "pure flush keeps the patched code");
    bus_write32(bus, pc + 8, 0x8D090004); // lw t1, 4(t0)
    bus->code_generation++;
    same = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(same == block, "changed words reuse the block slot");
    check(block->jit_entry == nullptr, "changed words drop the patched code");

    // The faulted guest PC is marked, so the rebuilt block takes the
    // checked path instead of faulting again.
    void* checked_entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(checked_entry != nullptr, "slow-PC block compiled");
    u64 checked_patches = jit_patch_count(cache->jit);
    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    (void)((u32 (*)(Cpu*, Bus*, CodeCache*, u64))checked_entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    check(jit_patch_count(cache->jit) == checked_patches,
          "slow-PC mark avoids a refault");

    // A mapping change clears the marks, so the fresh block faults once.
    bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
    cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
    CachedBlock* rebuilt = code_cache_lookup(cache, bus, pc, nullptr, 0);
    void* refault_entry = cache->jit->compile(cache->jit->ctx, bus, rebuilt);
    check(refault_entry != nullptr, "post-map-change block compiled");
    u64 refault_patches = jit_patch_count(cache->jit);
    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    (void)((u32 (*)(Cpu*, Bus*, CodeCache*, u64))refault_entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    check(jit_patch_count(cache->jit) == refault_patches + 1,
          "mapping change clears the slow-PC mark");

    // A device store faults, patches, applies once, and stops the block.
    u32 store_pc = 0x00100D40;
    bus_write32(bus, store_pc + 0, 0x3C081F80);  // lui t0, 0x1F80
    bus_write32(bus, store_pc + 4, 0x35081074);  // ori t0, t0, 0x1074
    bus_write32(bus, store_pc + 8, 0x24090000);  // addiu t1, zero, 0
    bus_write32(bus, store_pc + 12, 0xAD090000); // sw t1, 0(t0)
    bus_write32(bus, store_pc + 16, 0x240A1234); // addiu t2, zero, 0x1234
    CachedBlock* store_block =
        code_cache_lookup(cache, bus, store_pc, nullptr, 0);
    check(store_block != nullptr, "fastmem store block built");
    void* store_entry = cache->jit->compile(cache->jit->ctx, bus, store_block);
    check(store_entry != nullptr, "fastmem store block compiled");

    u64 store_patches = jit_patch_count(cache->jit);
    reset_cpu_for_program(machine, store_pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    u32 store_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))store_entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    check(jit_patch_count(cache->jit) == store_patches + 1,
          "first device store patches once");
    check(bus->immediate, "patched device store sets immediate");
    check(machine->cpu.gpr[10] == 0, "patched device store stops the block");
    Cpu store_cpu = machine->cpu;

    reset_cpu_for_program(machine, store_pc);
    bus->fault = false;
    u32 store_block_cycles = cpu_run_block(&machine->cpu, bus, store_block);
    check_cpu_same(&store_cpu, &machine->cpu,
                   "patched device store matches the interpreter");
    check(store_cycles == store_block_cycles,
          "patched device store cycles match the interpreter");
  }
  arena_destroy(arena);
}

struct CountingDevice {
  u32 writes;
  u32 value;
  u32 width;
};

static u32 counting_device_read(void*, u32, u32) { return 0; }

static void counting_device_write(void* ctx, u32, u32 value, u32 width) {
  CountingDevice* device = (CountingDevice*)ctx;
  device->writes++;
  device->value = value;
  device->width = width;
}

static void run_jit_entry_once(Machine* machine, void* entry, u32 pc,
                               u32* out_cycles) {
  CodeCache* cache = &machine->cache;
  reset_cpu_for_program(machine, pc);
  machine->bus.fault = false;
  machine->bus.immediate = false;
  if (cache->jit->bind != nullptr) {
    cache->jit->bind(cache->jit->ctx, &machine->bus);
  }
  *out_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
      &machine->cpu, &machine->bus, nullptr, 0);
  if (cache->jit->unbind != nullptr) {
    cache->jit->unbind(cache->jit->ctx);
  }
}

static void check_jit_matches_block_prefix(Machine* machine, CachedBlock* block,
                                           Cpu const* jit_cpu, u32 jit_cycles,
                                           u32 pc, char const* label) {
  u32 partial_count = block->count;
  if (jit_cpu->current_pc >= block->pc &&
      jit_cpu->current_pc < block->pc + 4u * (u32)block->count) {
    partial_count = (jit_cpu->current_pc - block->pc) / 4u + 1u;
  }
  CachedBlock partial = *block;
  partial.count = (u8)partial_count;
  reset_cpu_for_program(machine, pc);
  machine->bus.fault = false;
  machine->bus.immediate = false;
  u32 ref_cycles = cpu_run_block(&machine->cpu, &machine->bus, &partial);
  check_cpu_same(jit_cpu, &machine->cpu, label);
  check(jit_cycles == ref_cycles, label);
}

static void test_jit_fastmem_faults() {
  Arena* arena = arena_create(64 << 20);
  u32 bios_word = 0xDEADBEEFu;
  MachineConfig config{
      .bios = (u8 const*)&bios_word,
      .bios_len = (iz)sizeof(bios_word),
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  if (bus->fastmem_base == nullptr) {
    arena_destroy(arena);
    return;
  }
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "fastmem faults JIT created");

  // The first valid scratchpad access faults through the window guard,
  // patches once to the direct host-pointer stub, and still matches the
  // interpreter's architectural state and cycles.
  u32 scratch_pc = 0x00100E00;
  bus_write32(bus, 0x1F800000, 0x11223344u);
  bus_write32(bus, scratch_pc + 0, 0x3C081F80); // lui t0, 0x1F80
  bus_write32(bus, scratch_pc + 4, 0x8D090000); // lw t1, 0(t0)
  bus_write32(bus, scratch_pc + 8, 0); // nop so the load commits immediately
  CachedBlock* block = code_cache_lookup(cache, bus, scratch_pc, nullptr, 0);
  check(block != nullptr, "fastmem scratch block built");
  void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem scratch block compiled");
  u64 patches = jit_patch_count(cache->jit);
  u32 jit_cycles = 0;
  run_jit_entry_once(machine, entry, scratch_pc, &jit_cycles);
  Cpu jit_cpu = machine->cpu;
  check(jit_patch_count(cache->jit) == patches + 1,
        "first scratchpad access patches once");
  check(jit_cpu.gpr[9] == 0x11223344u, "scratchpad value loaded");
  check_jit_matches_block_prefix(machine, block, &jit_cpu, jit_cycles,
                                 scratch_pc,
                                 "patched scratchpad matches interpreter");

  run_jit_entry_once(machine, entry, scratch_pc, &jit_cycles);
  check(jit_patch_count(cache->jit) == patches + 1,
        "patched scratchpad callsite converges");

  // A BIOS store faults on the read-only view, patches once, and the checked
  // path discards the write without changing the ROM image.
  u32 bios_pc = 0x00100E40;
  bus_write32(bus, bios_pc + 0, 0x3C081FC0);  // lui t0, 0x1FC0
  bus_write32(bus, bios_pc + 4, 0x24091111);  // addiu t1, zero, 0x1111
  bus_write32(bus, bios_pc + 8, 0xAD090000);  // sw t1, 0(t0)
  bus_write32(bus, bios_pc + 12, 0x8D0A0000); // lw t2, 0(t0)
  block = code_cache_lookup(cache, bus, bios_pc, nullptr, 0);
  check(block != nullptr, "fastmem BIOS store block built");
  entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem BIOS store block compiled");
  patches = jit_patch_count(cache->jit);
  run_jit_entry_once(machine, entry, bios_pc, &jit_cycles);
  Cpu bios_cpu = machine->cpu;
  check(jit_patch_count(cache->jit) == patches + 1,
        "first BIOS store fault patches once");
  check(bus_read32(bus, 0x1FC00000) == 0xDEADBEEFu,
        "BIOS store leaves the image unchanged");
  check_jit_matches_block_prefix(machine, block, &bios_cpu, jit_cycles, bios_pc,
                                 "patched BIOS store matches interpreter");

  // A misaligned access takes the checked path before any host access, so it
  // never patches the slot and raises AdEL with BADVADDR.
  u32 misaligned_pc = 0x00100E80;
  bus_write32(bus, misaligned_pc + 0, 0x3C080010);  // lui t0, 0x0010
  bus_write32(bus, misaligned_pc + 4, 0x35080081);  // ori t0, t0, 0x0081
  bus_write32(bus, misaligned_pc + 8, 0x8D090000);  // lw t1, 0(t0)
  bus_write32(bus, misaligned_pc + 12, 0x240A0001); // addiu t2, zero, 1
  block = code_cache_lookup(cache, bus, misaligned_pc, nullptr, 0);
  check(block != nullptr, "fastmem misaligned block built");
  entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem misaligned block compiled");
  patches = jit_patch_count(cache->jit);
  run_jit_entry_once(machine, entry, misaligned_pc, &jit_cycles);
  Cpu misaligned_cpu = machine->cpu;
  check(jit_patch_count(cache->jit) == patches,
        "misaligned access does not patch");
  check((misaligned_cpu.cop0[COP0_CAUSE] & 0x7Cu) == (EXC_ADEL << 2),
        "misaligned load raises AdEL");
  check(misaligned_cpu.cop0[COP0_BADVADDR] == 0x00100081u,
        "misaligned load records BADVADDR");
  check_jit_matches_block_prefix(machine, block, &misaligned_cpu, jit_cycles,
                                 misaligned_pc,
                                 "misaligned load matches interpreter");

  // KSEG2 is unmapped: the first access patches and the checked path raises
  // DBE instead of aliasing RAM.
  u32 kseg2_pc = 0x00100EC0;
  bus_write32(bus, kseg2_pc + 0, 0x3C08C000); // lui t0, 0xC000
  bus_write32(bus, kseg2_pc + 4, 0x8D090000); // lw t1, 0(t0)
  bus_write32(bus, kseg2_pc + 8, 0x240A0001); // addiu t2, zero, 1
  block = code_cache_lookup(cache, bus, kseg2_pc, nullptr, 0);
  check(block != nullptr, "fastmem KSEG2 block built");
  entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem KSEG2 block compiled");
  patches = jit_patch_count(cache->jit);
  run_jit_entry_once(machine, entry, kseg2_pc, &jit_cycles);
  Cpu kseg2_cpu = machine->cpu;
  bool jit_fault = bus->fault;
  check(jit_patch_count(cache->jit) == patches + 1,
        "first KSEG2 fault patches once");
  check((kseg2_cpu.cop0[COP0_CAUSE] & 0x7Cu) == (EXC_DBE << 2),
        "KSEG2 load raises DBE");
  check_jit_matches_block_prefix(machine, block, &kseg2_cpu, jit_cycles,
                                 kseg2_pc, "KSEG2 load matches interpreter");
  check(jit_fault == bus->fault && bus->fault,
        "KSEG2 fault matches interpreter");

  // A registered device store faults, patches, and reaches the device exactly
  // once per guest store even when the block is retried.
  CountingDevice device{};
  check(bus_register(bus, 0x1F804000, 0x100, counting_device_read,
                     counting_device_write, &device, RegionKind::OnDie),
        "counting device registered");
  u32 store_pc = 0x00100F00;
  bus_write32(bus, store_pc + 0, 0x3C081F80);  // lui t0, 0x1F80
  bus_write32(bus, store_pc + 4, 0x35084000);  // ori t0, t0, 0x4000
  bus_write32(bus, store_pc + 8, 0x24091234);  // addiu t1, zero, 0x1234
  bus_write32(bus, store_pc + 12, 0xAD090000); // sw t1, 0(t0)
  bus_write32(bus, store_pc + 16, 0x240A5678); // addiu t2, zero, 0x5678
  block = code_cache_lookup(cache, bus, store_pc, nullptr, 0);
  check(block != nullptr, "fastmem device store block built");
  entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem device store block compiled");
  patches = jit_patch_count(cache->jit);
  run_jit_entry_once(machine, entry, store_pc, &jit_cycles);
  Cpu store_cpu = machine->cpu;
  bool jit_immediate = bus->immediate;
  check(jit_patch_count(cache->jit) == patches + 1,
        "first device store fault patches once");
  check(device.writes == 1 && device.value == 0x1234u && device.width == 4,
        "faulting store reaches the device once");
  check(store_cpu.gpr[10] == 0, "device store stops the block");
  check(jit_immediate, "device store sets immediate");
  check_jit_matches_block_prefix(machine, block, &store_cpu, jit_cycles,
                                 store_pc,
                                 "patched device store matches interpreter");
  check(device.writes == 2, "interpreter device store reaches the device once");

  device.writes = 0;
  run_jit_entry_once(machine, entry, store_pc, &jit_cycles);
  check(jit_patch_count(cache->jit) == patches + 1,
        "patched device store does not fault again");
  check(device.writes == 1 && device.value == 0x1234u,
        "patched device store applies once per execution");

  arena_destroy(arena);
}

static void test_jit_selective_invalidation() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "selective invalidation JIT created");

  // Establish the initial JIT generations before compiling test blocks
  // manually.
  reset_cpu_for_program(machine, 0x00100000);
  cpu_run_until(&machine->cpu, bus, cache, 0, {});

  u32 const pc_a = 0x00102000;
  bus_write32(bus, pc_a + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc_a + 4, pc_a);
  bus_write32(bus, pc_a + 8, 0);
  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  check(block_a != nullptr && code_cache_compile_jit(cache, bus, block_a),
        "selective invalidation first block compiled");

  u32 const pc_b = 0x00102400;
  bus_write32(bus, pc_b + 0, 0x3C081F80); // lui t0, 0x1F80
  bus_write32(bus, pc_b + 4, 0x35081070); // ori t0, t0, 0x1070
  bus_write32(bus, pc_b + 8, 0x8D090000); // lw t1, 0(t0)
  write_jump(machine, pc_b + 12, pc_b);
  bus_write32(bus, pc_b + 16, 0);
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_b != nullptr && block_b != block_a,
        "selective invalidation second block built");
  check(code_cache_compile_jit(cache, bus, block_b),
        "selective invalidation second block compiled");

  void* b_entry = block_b->jit_entry;
  void* b_chain_entry = block_b->jit_chain_entry;
  u32 cycles = 0;
  run_jit_entry_once(machine, b_entry, pc_b, &cycles);
  u64 patches_after_first = jit_patch_count(cache->jit);
  if (bus->fastmem_base != nullptr) {
    check(patches_after_first > 0,
          "unchanged block patches a fastmem callsite");
  }

  // Change only block A's word and advance the code generation.
  bus_write32(bus, pc_a + 0, 0x24080002); // addiu t0, zero, 2
  bus->code_generation++;
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});

  check(block_a->jit_entry == nullptr, "changed block JIT entry retired");
  check(block_a->jit_chain_entry == nullptr,
        "changed block chain entry retired");
  check(block_a->jit_span_rx == nullptr, "changed block span pointer retired");
  check(block_a->jit_state == JitState::None,
        "changed block state reset for rebuild");
  check(block_b->jit_entry == b_entry,
        "unchanged block keeps its compiled entry");
  check(block_b->jit_chain_entry == b_chain_entry,
        "unchanged block keeps its chain entry");
  check(block_b->jit_span_rx != nullptr, "unchanged block keeps its span");
  check(block_b->jit_state == JitState::Compiled,
        "unchanged block stays compiled");
  check(jit_patch_count(cache->jit) == patches_after_first,
        "unchanged block keeps its patched callsites");

  run_jit_entry_once(machine, b_entry, pc_b, &cycles);
  check(jit_patch_count(cache->jit) == patches_after_first,
        "unchanged block does not re-fault after invalidation");

  CachedBlock* rebuilt_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  check(rebuilt_a != nullptr && rebuilt_a->jit_entry == nullptr,
        "changed block rebuilds cold");
  check(code_cache_compile_jit(cache, bus, rebuilt_a),
        "changed block recompiles");
  run_jit_entry_once(machine, rebuilt_a->jit_entry, pc_a, &cycles);
  check(machine->cpu.gpr[8] == 2, "changed block executes its new word");

  arena_destroy(arena);
}

static void test_jit_chain_compiles_successor() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "chain compile JIT created");

  u32 const pc_a = 0x00103000;
  u32 const pc_b = 0x00103400;
  bus_write32(bus, pc_a + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc_a + 4, pc_b);
  bus_write32(bus, pc_a + 8, 0);
  bus_write32(bus, pc_b + 0, 0x24090002); // addiu t1, zero, 2
  write_jump(machine, pc_b + 4, pc_b);
  bus_write32(bus, pc_b + 8, 0);

  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  check(block_a != nullptr && code_cache_compile_jit(cache, bus, block_a),
        "chain compile first block compiled");
  u64 const compiles_before = jit_compile_count(cache->jit);
  check(compiles_before == 1, "chain compile starts with one compiled block");

  reset_cpu_for_program(machine, pc_a);
  bus->fault = false;
  bus->immediate = false;
  cache->jit->bind(cache->jit->ctx, bus);
  (void)((u32 (*)(Cpu*, Bus*, CodeCache*, u64))block_a->jit_entry)(
      &machine->cpu, bus, cache, 100);
  cache->jit->unbind(cache->jit->ctx);

  check(jit_compile_count(cache->jit) == compiles_before + 1,
        "chain resolver compiles an uncompiled successor");
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_b != nullptr && block_b->jit_entry != nullptr,
        "successor has a compiled entry");
  check(machine->cpu.gpr[9] == 2,
        "chain resolver enters the freshly compiled successor");

  arena_destroy(arena);
}

static void test_jit_chain_interrupt_boundary() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "chain interrupt JIT created");

  u32 const pc_a = 0x00104000;
  u32 const pc_b = 0x00104400;
  bus_write32(bus, pc_a + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc_a + 4, pc_b);
  bus_write32(bus, pc_a + 8, 0);
  bus_write32(bus, pc_b + 0, 0x24090002); // addiu t1, zero, 2
  write_jump(machine, pc_b + 4, pc_b);
  bus_write32(bus, pc_b + 8, 0);

  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_a != nullptr && block_b != nullptr,
        "chain interrupt blocks built");
  check(code_cache_compile_jit(cache, bus, block_a) &&
            code_cache_compile_jit(cache, bus, block_b),
        "chain interrupt blocks compiled");

  reset_cpu_for_program(machine, pc_a);
  machine->cpu.irq_pending = 1;
  bus->fault = false;
  bus->immediate = false;
  cache->jit->bind(cache->jit->ctx, bus);
  (void)((u32 (*)(Cpu*, Bus*, CodeCache*, u64))block_a->jit_entry)(
      &machine->cpu, bus, cache, 100);
  cache->jit->unbind(cache->jit->ctx);

  check(machine->cpu.gpr[9] == 0,
        "pending interrupt prevents chaining into the successor");
  check(machine->cpu.pc == pc_b,
        "chain boundary leaves the successor pc for the runner");

  // The runner now takes the pending interrupt before the successor executes.
  machine->cpu.cop0[COP0_SR] = SR_IEC | CAUSE_IP2;
  machine->cpu.cop0[COP0_CAUSE] = CAUSE_IP2;
  u64 const deadline = machine->cpu.cycles_total + 1;
  cpu_run_until(&machine->cpu, bus, cache, deadline, {});
  check(machine->cpu.cop0[COP0_EPC] == pc_b,
        "runner takes the interrupt at the chain boundary EPC");
  check(machine->cpu.gpr[9] == 0, "interrupted successor does not execute");

  arena_destroy(arena);
}

static void test_jit_fastmem_single_step(bool fastmem) {
  Arena* arena = arena_create(64 << 20);
  u32 bios_word = 0xDEADBEEFu;
  MachineConfig config{
      .bios = (u8 const*)&bios_word,
      .bios_len = (iz)sizeof(bios_word),
      .fastmem = fastmem,
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  if (cache->jit == nullptr) {
    cache->jit = jit_create(machine->persistent);
  }
  check_mode(cache->jit != nullptr, fastmem, "single-step JIT created");

  u32 pc = 0x00100E00;
  bus_write32(bus, 0x00100080, 0xCAFEBABEu);
  bus_write32(bus, pc + 0, 0x3C080010);  // lui t0, 0x0010
  bus_write32(bus, pc + 4, 0x35080080);  // ori t0, t0, 0x80
  bus_write32(bus, pc + 8, 0x24091234);  // addiu t1, zero, 0x1234
  bus_write32(bus, pc + 12, 0xAD090000); // sw t1, 0(t0)
  bus_write32(bus, pc + 16, 0x8D0A0000); // lw t2, 0(t0)
  bus_write32(bus, pc + 20, 0x3C0B1F80); // lui t3, 0x1F80
  bus_write32(bus, pc + 24, 0x8D6C1070); // lw t4, 0x1070(t3)
  bus_write32(bus, pc + 28, 0x3C0D1FC0); // lui t5, 0x1FC0
  bus_write32(bus, pc + 32, 0x8DAE0000); // lw t6, 0(t5)
  bus_write32(bus, pc + 36, 0x014C7821); // addu t7, t2, t4
  bus_write32(bus, pc + 40, 0);          // nop

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check_mode(block != nullptr && block->count >= 10, fastmem,
             "single-step block built");
  void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check_mode(entry != nullptr, fastmem, "single-step block compiled");

  reset_cpu_for_program(machine, pc);
  bus->fault = false;
  cache->jit->bind(cache->jit->ctx, bus);
  u32 jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
      &machine->cpu, bus, nullptr, 0);
  cache->jit->unbind(cache->jit->ctx);
  Cpu jit_cpu = machine->cpu;

  // The JIT stops at the first access that cannot take the direct path. Run
  // the block interpreter over the same op prefix and compare.
  u32 partial_count = (jit_cpu.current_pc - pc) / 4 + 1;
  CachedBlock partial = *block;
  partial.count = (u8)partial_count;
  reset_cpu_for_program(machine, pc);
  bus->fault = false;
  u32 block_cycles = cpu_run_block(&machine->cpu, bus, &partial);
  check_cpu_same(&jit_cpu, &machine->cpu,
                 "fastmem JIT matches the block runner");
  check_mode(jit_cycles == block_cycles, fastmem,
             "fastmem JIT cycles match the block runner");

  machine_destroy(machine);
  arena_destroy(arena);
}

static void test_jit_fastmem_single_step() {
  test_jit_fastmem_single_step(false);
  test_jit_fastmem_single_step(true);
}

static void test_jit_memory_differential() {
  Arena* arena = arena_create(64 << 20);
  u32 bios_word = 0xDEADBEEFu;
  MachineConfig config{
      .bios = (u8 const*)&bios_word,
      .bios_len = (iz)sizeof(bios_word),
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  // RAM store, load, and a dependent read.
  u32 pc = 0x00100800;
  bus_write32(bus, pc + 0, 0x3C080010);  // lui t0, 0x0010
  bus_write32(bus, pc + 4, 0x35080080);  // ori t0, t0, 0x0080
  bus_write32(bus, pc + 8, 0x24091234);  // addiu t1, zero, 0x1234
  bus_write32(bus, pc + 12, 0xAD090000); // sw t1, 0(t0)
  bus_write32(bus, pc + 16, 0x8D0A0000); // lw t2, 0(t0)
  bus_write32(bus, pc + 20, 0x014A5821); // addu t3, t2, t2
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr, "jit RAM block built");
  check_jit_block(machine, block, pc, "jit RAM load/store matches");

  // Misaligned load takes the checked path and raises AdEL.
  u32 misaligned = 0x00100840;
  bus_write32(bus, misaligned + 0, 0x3C080010); // lui t0, 0x0010
  bus_write32(bus, misaligned + 4, 0x35080081); // ori t0, t0, 0x0081
  bus_write32(bus, misaligned + 8, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, misaligned, nullptr, 0);
  check(block != nullptr, "jit misaligned block built");
  check_jit_block(machine, block, misaligned, "jit misaligned load matches");

  // The KUSEG hole and KSEG2 must fault, not alias RAM.
  u32 const hole_bases[] = {0x20000000, 0x40000000, 0x60000000, 0xC0000000};
  for (u32 i = 0; i < countof(hole_bases); i++) {
    u32 hole = 0x00100880 + i * 0x40;
    bus_write32(bus, hole + 0, 0x3C080000 | (hole_bases[i] >> 16)); // lui t0
    bus_write32(bus, hole + 4, 0x8D090000); // lw t1, 0(t0)
    block = code_cache_lookup(cache, bus, hole, nullptr, 0);
    check(block != nullptr, "jit hole block built");
    check_jit_block(machine, block, hole, "jit hole load matches");
  }

  // A store to the KUSEG hole raises DBE rather than writing RAM.
  u32 hole_store = 0x00100980;
  bus_write32(bus, hole_store + 0, 0x3C082000); // lui t0, 0x2000
  bus_write32(bus, hole_store + 4, 0x24090001); // addiu t1, zero, 1
  bus_write32(bus, hole_store + 8, 0xAD090000); // sw t1, 0(t0)
  block = code_cache_lookup(cache, bus, hole_store, nullptr, 0);
  check(block != nullptr, "jit hole store block built");
  check_jit_block(machine, block, hole_store, "jit hole store matches");

  // BIOS and scratchpad reads use the JIT fastmem/scratch paths.
  u32 bios = 0x001009C0;
  bus_write32(bus, bios + 0, 0x3C081FC0); // lui t0, 0x1FC0
  bus_write32(bus, bios + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, bios, nullptr, 0);
  check(block != nullptr, "jit BIOS block built");
  check_jit_block(machine, block, bios, "jit BIOS read matches");

  u32 scratch = 0x00100A00;
  bus_write32(bus, scratch + 0, 0x3C081F80); // lui t0, 0x1F80
  bus_write32(bus, scratch + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, scratch, nullptr, 0);
  check(block != nullptr, "jit scratch block built");
  check_jit_block(machine, block, scratch, "jit scratch read matches");

  // The scratch tail faults even though it shares the host page, and the
  // KSEG1 alias is a guard.
  u32 scratch_tail = 0x00100A20;
  bus_write32(bus, scratch_tail + 0, 0x3C081F80); // lui t0, 0x1F80
  bus_write32(bus, scratch_tail + 4, 0x35080400); // ori t0, t0, 0x400
  bus_write32(bus, scratch_tail + 8, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, scratch_tail, nullptr, 0);
  check(block != nullptr, "jit scratch tail block built");
  check_jit_block(machine, block, scratch_tail, "jit scratch tail faults");

  u32 scratch_kseg1 = 0x00100A60;
  bus_write32(bus, scratch_kseg1 + 0, 0x3C08BF80); // lui t0, 0xBF80
  bus_write32(bus, scratch_kseg1 + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, scratch_kseg1, nullptr, 0);
  check(block != nullptr, "jit KSEG1 scratch block built");
  check_jit_block(machine, block, scratch_kseg1, "jit KSEG1 scratch faults");

  // LWL/LWR merge against the pending load, which stays on the C helper.
  bus_write32(bus, 0x00100080, 0x11223344);
  u32 lwl = 0x00100A40;
  bus_write32(bus, lwl + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, lwl + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, lwl + 8, 0x89280003); // lwl t0, 3(t1)
  write_jump(machine, lwl + 12, lwl);
  bus_write32(bus, lwl + 16, 0);
  block = code_cache_lookup(cache, bus, lwl, nullptr, 0);
  check(block != nullptr, "jit lwl block built");
  check_jit_block(machine, block, lwl, "jit lwl merge-base matches");

  u32 lwr = 0x00100A80;
  bus_write32(bus, lwr + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, lwr + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, lwr + 8, 0x99280000); // lwr t0, 0(t1)
  write_jump(machine, lwr + 12, lwr);
  bus_write32(bus, lwr + 16, 0);
  block = code_cache_lookup(cache, bus, lwr, nullptr, 0);
  check(block != nullptr, "jit lwr block built");
  check_jit_block(machine, block, lwr, "jit lwr merge-base matches");

  // KSEG0 and KSEG1 RAM aliases are direct window accesses.
  u32 const alias_bases[] = {0x80100000u, 0xA0100000u};
  for (u32 i = 0; i < countof(alias_bases); i++) {
    u32 alias = 0x00100AC0 + i * 0x40;
    u32 base = alias_bases[i];
    bus_write32(bus, alias + 0,
                0x3C080000u | (base >> 16));  // lui t0, base >> 16
    bus_write32(bus, alias + 4, 0x35080080);  // ori t0, t0, 0x80
    bus_write32(bus, alias + 8, 0x24091234);  // addiu t1, zero, 0x1234
    bus_write32(bus, alias + 12, 0xAD090000); // sw t1, 0(t0)
    bus_write32(bus, alias + 16, 0x8D0A0000); // lw t2, 0(t0)
    bus_write32(bus, alias + 20, 0x014A5821); // addu t3, t2, t2
    block = code_cache_lookup(cache, bus, alias, nullptr, 0);
    check(block != nullptr, "jit segment alias block built");
    check_jit_block(machine, block, alias, "jit segment alias matches");
  }

  // The RAM mirror above 2 MiB reads the window alias, not the low bank.
  bus_write32(bus, 0x00000020, 0xCAFEBABEu);
  u32 mirror = 0x00100B40;
  bus_write32(bus, mirror + 0, 0x3C080060); // lui t0, 0x0060
  bus_write32(bus, mirror + 4, 0x8D090020); // lw t1, 0x20(t0)
  block = code_cache_lookup(cache, bus, mirror, nullptr, 0);
  check(block != nullptr, "jit RAM mirror block built");
  check_jit_block(machine, block, mirror, "jit RAM mirror matches");

  // KSEG1 BIOS reads and discarded BIOS stores.
  u32 bios_alias = 0x00100B80;
  bus_write32(bus, bios_alias + 0, 0x3C08BFC0); // lui t0, 0xBFC0
  bus_write32(bus, bios_alias + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, bios_alias, nullptr, 0);
  check(block != nullptr, "jit KSEG1 BIOS block built");
  check_jit_block(machine, block, bios_alias, "jit KSEG1 BIOS read matches");

  u32 bios_store = 0x00100BC0;
  bus_write32(bus, bios_store + 0, 0x3C081FC0);  // lui t0, 0x1FC0
  bus_write32(bus, bios_store + 4, 0x24091111);  // addiu t1, zero, 0x1111
  bus_write32(bus, bios_store + 8, 0xAD090000);  // sw t1, 0(t0)
  bus_write32(bus, bios_store + 12, 0x8D0A0000); // lw t2, 0(t0)
  block = code_cache_lookup(cache, bus, bios_store, nullptr, 0);
  check(block != nullptr, "jit BIOS store block built");
  check_jit_block(machine, block, bios_store, "jit BIOS store discards");

  // The DEV2 mirror keeps the same direct BIOS path through 0x1FF00000.
  bus_write32(bus, 0x1F801010, 0x0016243Fu);
  u32 bios_mirror = 0x00100C00;
  bus_write32(bus, bios_mirror + 0, 0x3C081FF0); // lui t0, 0x1FF0
  bus_write32(bus, bios_mirror + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, bios_mirror, nullptr, 0);
  check(block != nullptr, "jit BIOS mirror block built");
  check_jit_block(machine, block, bios_mirror, "jit BIOS mirror matches");
  bus_write32(bus, 0x1F801010, 0x0013243Fu);

  // A zero base register makes the address constant at compile time.
  bus_write32(bus, 0x00000040, 0x13572468u);
  u32 constant = 0x00100C40;
  bus_write32(bus, constant + 0, 0x8C090040);  // lw t1, 0x40(zero)
  bus_write32(bus, constant + 4, 0x24092222);  // addiu t1, zero, 0x2222
  bus_write32(bus, constant + 8, 0xAC090044);  // sw t1, 0x44(zero)
  bus_write32(bus, constant + 12, 0x8C0A0044); // lw t2, 0x44(zero)
  block = code_cache_lookup(cache, bus, constant, nullptr, 0);
  check(block != nullptr, "jit constant address block built");
  check_jit_block(machine, block, constant, "jit constant address matches");

  arena_destroy(arena);
}

static void test_jit_unaligned_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "unaligned differential JIT created");

  u32 case_index = 0;
  auto check_block = [&](u32 pc, u32 base, u32 reg9, u32 mem_addr,
                         u32 mem_before, bool touch_mem, bool expect_patch,
                         char const* label) {
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, label);
    void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(entry != nullptr, label);
    auto prepare = [&]() {
      reset_cpu_for_program(machine, pc);
      machine->cpu.gpr[8] = base;
      machine->cpu.gpr[9] = reg9;
      bus->fault = false;
      bus->immediate = false;
      if (touch_mem) {
        bus_write32(bus, mem_addr, mem_before);
      }
    };
    prepare();
    u64 const patches_before = jit_patch_count(cache->jit);
    cache->jit->bind(cache->jit->ctx, bus);
    u32 const jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
        &machine->cpu, bus, cache, 0);
    cache->jit->unbind(cache->jit->ctx);
    Cpu const jit_cpu = machine->cpu;
    bool const jit_fault = bus->fault;
    bool const jit_immediate = bus->immediate;
    u32 const jit_mem = bus_read32(bus, mem_addr);
    if (expect_patch) {
      check(jit_patch_count(cache->jit) > patches_before, label);
    }

    prepare();
    u32 const ref_cycles = cpu_run_block(&machine->cpu, bus, block);
    bool const ref_fault = bus->fault;
    bool const ref_immediate = bus->immediate;
    u32 const ref_mem = bus_read32(bus, mem_addr);
    check_cpu_same(&jit_cpu, &machine->cpu, label);
    check(jit_cycles == ref_cycles, label);
    check(jit_fault == ref_fault, label);
    check(jit_immediate == ref_immediate, label);
    check(jit_mem == ref_mem, label);
  };

  u32 const code_base = 0x001A0000;
  u32 const mem_addr = 0x00100080;
  u32 const word = 0x89ABCDEFu;
  u32 const initial_dest = 0x55AA33CCu;
  u32 const load_ops[] = {0x22u, 0x26u}; // lwl, lwr
  for (u32 op_index = 0; op_index < countof(load_ops); op_index++) {
    for (u32 align = 0; align < 4; align++) {
      for (u32 mode = 0; mode < 3; mode++) {
        u32 const pc = code_base + case_index * 0x20u;
        case_index++;
        u32 pos = pc;
        bus_write32(bus, pos, encode_i(load_ops[op_index], 8, 9, align));
        pos += 4;
        if (mode == 0) {
          bus_write32(bus, pos, encode_i(0x09, 0, 10, 1)); // immediate
        } else if (mode == 1) {
          bus_write32(bus, pos, encode_r(9, 9, 10, 0, 0x20)); // delayed read
        } else {
          bus_write32(bus, pos, encode_i(0x09, 0, 9, 0x77)); // cancel
        }
        pos += 4;
        bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
        pos += 4;
        bus_write32(bus, pos, 0);
        check_block(pc, mem_addr, initial_dest, mem_addr, word, true, false,
                    "unaligned load alignment/merge matches");
      }
    }
  }

  u32 const store_ops[] = {0x2Au, 0x2Eu}; // swl, swr
  u32 const data_values[] = {0x00000000u, 0xFFFFFFFFu, 0x89ABCDEFu,
                             0x12345678u};
  u32 const before_values[] = {0xA1B2C3D4u, 0x00000000u};
  for (u32 op_index = 0; op_index < countof(store_ops); op_index++) {
    for (u32 align = 0; align < 4; align++) {
      for (u32 d = 0; d < countof(data_values); d++) {
        u32 const before = before_values[(d + align) & 1u];
        u32 const pc = code_base + case_index * 0x20u;
        case_index++;
        u32 pos = pc;
        bus_write32(bus, pos, encode_i(store_ops[op_index], 8, 9, align));
        pos += 4;
        bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
        pos += 4;
        bus_write32(bus, pos, 0);
        check_block(pc, mem_addr, data_values[d], mem_addr, before, true,
                    false, "unaligned store merge matches");
      }
    }
  }

  // A byte-addressed access at the last bytes of a mapped RAM page still
  // touches one aligned word inside the page.
  u32 const boundary_base = 0x001FFFFCu;
  for (u32 op_index = 0; op_index < countof(load_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(load_ops[op_index], 8, 9, 3));
    pos += 4;
    bus_write32(bus, pos, encode_i(0x09, 0, 10, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, boundary_base, initial_dest, boundary_base, word, true,
                false, "unaligned page-end load matches");
  }

  // Scratchpad bytes take the guarded-window fault stub and checked helper.
  u32 const scratch_addr = 0x1F800100u;
  for (u32 op_index = 0; op_index < countof(load_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(load_ops[op_index], 8, 9, 1));
    pos += 4;
    bus_write32(bus, pos, encode_i(0x09, 0, 10, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, scratch_addr, initial_dest, scratch_addr, word, true, true,
                "unaligned scratchpad load matches");
  }
  for (u32 op_index = 0; op_index < countof(store_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(store_ops[op_index], 8, 9, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, scratch_addr, word, scratch_addr, 0xA1B2C3D4u, true, true,
                "unaligned scratchpad store matches");
  }

  // Unmapped KSEG2 faults at the checked aligned-word read and raises DBE.
  for (u32 op_index = 0; op_index < countof(load_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(load_ops[op_index], 8, 9, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, 0xC0000100u, initial_dest, mem_addr, word, true, true,
                "unaligned KSEG2 fault matches");
  }

  // BIOS says read-only: SWL/SWR read succeeds and the store fault patches
  // to the slow helper, which discards the write.
  u32 const bios_addr = 0x1FC00010u;
  for (u32 op_index = 0; op_index < countof(store_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(store_ops[op_index], 8, 9, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, bios_addr, 0x76543210u, bios_addr, 0u, false, true,
                "unaligned BIOS store matches");
  }

  arena_destroy(arena);
}

static void test_jit_isolated_mode(bool fastmem) {
  Arena* arena = arena_create(64 << 20);
  MachineConfig config{
      .fastmem = fastmem,
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check_mode(cache->jit != nullptr, fastmem, "isolated-mode JIT created");

  // IS1 enables isolated i-cache data storage; TAG stays clear so code-word
  // storage is addressed. ps1_docs/system/memorycontrol.md ("FFFE0130h - BCC").
  bus_write32(bus, 0xFFFE0130, 0x00000800);
  bus_write32(bus, 0x00100080, 0x12345678u);

  // Each iteration enters isolated mode with SR.IsC, stores and loads through
  // the isolated i-cache path, leaves isolated mode, then performs a normal
  // cached-mode load from the same address. The loop makes the SR-writing and
  // cached-mode blocks hot enough for the JIT.
  u32 pc = 0x00103000;
  u32 loop_pc = pc + 12;
  u32 branch_pc = pc + 52;
  u32 branch_offset = ((loop_pc - (branch_pc + 4)) >> 2) & 0xFFFFu;
  u32 stop_pc = pc + 60;
  bus_write32(bus, pc + 0, encode_i(0x0F, 0, 10, 0xAAAA));  // lui t2, 0xAAAA
  bus_write32(bus, pc + 4, encode_i(0x0D, 10, 10, 0x5555)); // ori t2
  bus_write32(bus, pc + 8, encode_i(0x09, 0, 13, 0));       // addiu t5, 0
  bus_write32(bus, pc + 12, encode_i(0x09, 13, 13, 1));     // addiu t5, 1
  bus_write32(bus, pc + 16, encode_i(0x0F, 0, 9, 0x0001));  // lui t1, IsC
  // mtc0 t1, SR
  bus_write32(bus, pc + 20,
              (0x10u << 26) | (4u << 21) | (9u << 16) | (12u << 11));
  bus_write32(bus, pc + 24, encode_i(0x0F, 0, 8, 0x0010)); // lui t0, 0x0010
  bus_write32(bus, pc + 28, encode_i(0x0D, 8, 8, 0x0080)); // ori t0, 0x80
  bus_write32(bus, pc + 32, encode_i(0x2B, 8, 10, 0));     // sw t2, 0(t0)
  bus_write32(bus, pc + 36, encode_i(0x23, 8, 11, 0));     // lw t3, 0(t0)
  // mtc0 zero, SR
  bus_write32(bus, pc + 40, (0x10u << 26) | (4u << 21) | (12u << 11));
  bus_write32(bus, pc + 44, encode_i(0x23, 8, 12, 0));   // lw t4, 0(t0)
  bus_write32(bus, pc + 48, encode_i(0x0B, 13, 14, 80)); // sltiu t6, t5, 80
  bus_write32(bus, pc + 52, encode_i(0x05, 14, 0, branch_offset)); // bne
  bus_write32(bus, pc + 56, 0);                                    // delay slot
  bus_write32(bus, pc + 60, 0); // watch target

  reset_cpu_for_program(machine, pc);
  mem_zero(machine->cpu.icache_code, (iz)sizeof(machine->cpu.icache_code));
  mem_zero(machine->cpu.icache_tag, (iz)sizeof(machine->cpu.icache_tag));
  CpuWatch watch{&stop_pc, 1, nullptr};
  CpuRunStop stop = cpu_run_until(&machine->cpu, bus, cache, 1'000'000, watch);
  check_mode(stop == CpuRunStop::WatchPc, fastmem,
             "isolated-mode run reaches the watch pc");
  check_mode(jit_compile_count(cache->jit) > 0, fastmem,
             "isolated-mode run uses the JIT");
  check_mode(machine->cpu.gpr[11] == 0xAAAA5555u, fastmem,
             "isolated mode loads the i-cache value");
  check_mode(machine->cpu.gpr[12] == 0x12345678u, fastmem,
             "cached mode loads the RAM value");
  check_mode(bus_read32(bus, 0x00100080) == 0x12345678u, fastmem,
             "isolated stores leave RAM unchanged");
  Cpu jit_cpu = machine->cpu;

  reset_cpu_for_program(machine, pc);
  mem_zero(machine->cpu.icache_code, (iz)sizeof(machine->cpu.icache_code));
  mem_zero(machine->cpu.icache_tag, (iz)sizeof(machine->cpu.icache_tag));
  u32 steps = 0;
  while (machine->cpu.pc != stop_pc && steps++ < 100000) {
    cpu_step(&machine->cpu, bus);
  }
  check_mode(machine->cpu.pc == stop_pc, fastmem,
             "isolated-mode single-step reaches the watch pc");
  check_cpu_same(&jit_cpu, &machine->cpu,
                 "isolated-mode JIT matches single-step");
  check_mode(memcmp(jit_cpu.icache_code, machine->cpu.icache_code,
                    sizeof(jit_cpu.icache_code)) == 0,
             fastmem, "isolated-mode i-cache code matches single-step");

  machine_destroy(machine);
  arena_destroy(arena);
}

static void test_jit_isolated_mode() {
  test_jit_isolated_mode(false);
  test_jit_isolated_mode(true);
}

static void test_jit_exception_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  // Signed overflow in a normal op.
  u32 ovf = 0x00100680;
  bus_write32(bus, ovf + 0, 0x3C087FFF); // lui t0, 0x7FFF
  bus_write32(bus, ovf + 4, 0x3508FFFF); // ori t0, t0, 0xFFFF
  bus_write32(bus, ovf + 8, 0x21080001); // addi t0, t0, 1
  bus_write32(bus, ovf + 12, 0);
  CachedBlock* block = code_cache_lookup(cache, bus, ovf, nullptr, 0);
  check(block != nullptr && block->count >= 3, "jit overflow block built");
  check_jit_block(machine, block, ovf, "jit overflow matches");

  // Syscall stops the block before its successor.
  u32 sys = 0x001006C0;
  bus_write32(bus, sys + 0, 0x0000000C);
  bus_write32(bus, sys + 4, 0);
  block = code_cache_lookup(cache, bus, sys, nullptr, 0);
  check(block != nullptr && block->count >= 1, "jit syscall block built");
  check_jit_block(machine, block, sys, "jit syscall matches");

  // Overflow in a taken branch's delay slot sets EPC to the branch and BT.
  u32 ds = 0x00100700;
  bus_write32(bus, ds + 0, 0x3C087FFF);  // lui t0, 0x7FFF
  bus_write32(bus, ds + 4, 0x3508FFFF);  // ori t0, t0, 0xFFFF
  bus_write32(bus, ds + 8, 0x10000002);  // beq zero, zero, +2
  bus_write32(bus, ds + 12, 0x21080001); // addi t0, t0, 1 (delay slot)
  bus_write32(bus, ds + 16, 0);
  bus_write32(bus, ds + 20, 0);
  block = code_cache_lookup(cache, bus, ds, nullptr, 0);
  check(block != nullptr && block->count == 4,
        "jit delay-slot exception block built");
  check_jit_block(machine, block, ds, "jit delay-slot exception matches");

  arena_destroy(arena);
}

static void emit_test_load_imm(Bus* bus, u32* pos, u32 reg, u32 value) {
  bus_write32(bus, *pos, 0x3C000000u | (reg << 16) | (value >> 16));
  *pos += 4;
  bus_write32(bus, *pos,
              0x34000000u | (reg << 21) | (reg << 16) | (value & 0xFFFFu));
  *pos += 4;
}

static void test_jit_overflow_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "overflow differential JIT created");

  u32 const values[] = {
      0u,          1u,          2u,          0x7FFFFFFFu, 0x80000000u,
      0xFFFFFFFFu, 0x7FFFFFFEu, 0x80000001u, 0x40000000u, 0xC0000000u,
      0x0000FFFFu, 0xFFFF0000u, 0x12345678u, 0xDEADBEEFu,
  };
  u32 rng = 0x9E3779B9u;
  auto next = [&]() {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
  };
  u32 case_index = 0;
  for (u32 kind = 0; kind < 3; kind++) {
    for (u32 sample = 0; sample < 18; sample++) {
      u32 rs = sample < countof(values) ? values[sample] : next();
      u32 rt = sample < countof(values) ? values[countof(values) - 1 - sample]
                                        : next();
      s16 imm = (s16)(sample < countof(values)
                          ? (s32)values[countof(values) - 1 - sample]
                          : (s32)next());
      u32 pc = 0x00160000u + case_index * 0x40u;
      case_index++;
      u32 pos = pc;
      emit_test_load_imm(bus, &pos, 8, rs);
      if (kind != 2) {
        emit_test_load_imm(bus, &pos, 9, rt);
      }
      u32 op_pc = pos;
      if (kind == 0) {
        bus_write32(bus, pos, encode_r(8, 9, 10, 0, 0x20)); // add
      } else if (kind == 1) {
        bus_write32(bus, pos, encode_r(8, 9, 10, 0, 0x22)); // sub
      } else {
        bus_write32(bus, pos, encode_i(0x08, 8, 10, (u32)(u16)imm)); // addi
      }
      pos += 4;
      bus_write32(bus, pos, 0); // nop
      pos += 4;
      bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
      pos += 4;
      bus_write32(bus, pos, 0); // delay slot
      pos += 4;
      CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
      check(block != nullptr && (u32)block->count * 4u == pos - pc,
            "jit overflow differential block built");
      char label[64];
      std::snprintf(label, sizeof(label), "jit overflow case %u kind %u", sample,
                    kind);
      (void)op_pc;
      check_jit_block(machine, block, pc, label);
      check(block != nullptr, "jit overflow block stays available");
    }
  }

  // Overflow in branch delay slots preserves EPC and CAUSE.BD/BT.
  struct DelayCase {
    u32 rs;
    u32 rt;
    u32 op_inst;
  };
  DelayCase const delay_cases[] = {
      {0x7FFFFFFFu, 1u, encode_r(8, 9, 10, 0, 0x20)}, // add
      {0x80000000u, 1u, encode_r(8, 9, 10, 0, 0x22)}, // sub
      {0x7FFFFFFFu, 0u, encode_i(0x08, 8, 10, 1)},    // addi
  };
  for (u32 i = 0; i < countof(delay_cases); i++) {
    DelayCase const& item = delay_cases[i];
    u32 pc = 0x00168000u + i * 0x60u;
    u32 pos = pc;
    emit_test_load_imm(bus, &pos, 8, item.rs);
    if ((item.op_inst >> 26) == 0) {
      emit_test_load_imm(bus, &pos, 9, item.rt);
    }
    bus_write32(bus, pos, encode_i(0x04, 0, 0, 1)); // beq zero, zero, +1
    pos += 4;
    bus_write32(bus, pos, item.op_inst); // delay slot overflows
    pos += 4;
    bus_write32(bus, pos, 0x240B0055); // target marker
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "jit delay-slot overflow block built");
    char label[64];
    std::snprintf(label, sizeof(label), "jit delay-slot overflow case %u", i);
    check_jit_block(machine, block, pc, label);
  }

  arena_destroy(arena);
}

static void test_jit_block_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100000;
  bus_write32(bus, pc + 0, 0x24080003);  // addiu t0, zero, 3
  bus_write32(bus, pc + 4, 0x24090004);  // addiu t1, zero, 4
  bus_write32(bus, pc + 8, 0x01095021);  // addu t2, t0, t1
  bus_write32(bus, pc + 12, 0x000A5880); // sll t3, t2, 2
  write_jump(machine, pc + 16, pc);
  bus_write32(bus, pc + 20, 0); // nop

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 6, "jit differential block built");
  check_jit_block(machine, block, pc,
                  "jit block matches the block interpreter");

  u32 load_pc = 0x00100100;
  bus_write32(bus, 0x00100080, 0xDEADBEEFu);
  bus_write32(bus, load_pc + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, load_pc + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, load_pc + 8, 0x01085021); // addu t2, t0, t0
  write_jump(machine, load_pc + 12, load_pc);
  bus_write32(bus, load_pc + 16, 0);

  CachedBlock* load_block = code_cache_lookup(cache, bus, load_pc, nullptr, 0);
  check(load_block != nullptr && load_block->count == 5,
        "jit load block built");
  check_jit_block(machine, load_block, load_pc,
                  "jit load block matches the block interpreter");

  arena_destroy(arena);
}

static void test_jit_two_way_chain_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "two-way chain JIT created");

  u32 const base = 0x00190000u;
  u32 const func = base + 0x100u;
  u32 const exit_pc = base + 0x200u;
  u32 pos = base;
  auto emit = [&](u32 word) {
    bus_write32(bus, pos, word);
    pos += 4;
  };
  emit(encode_i(0x09, 8, 8, 1));  // addiu t0, t0, 1
  emit(encode_i(0x09, 0, 9, 50)); // addiu t1, zero, 50
  u32 const call1 = pos;
  emit(encode_j(0x03, func)); // jal func
  emit(0);
  u32 const call2 = pos;
  emit(encode_j(0x03, func)); // jal func
  emit(0);
  emit(encode_r(8, 9, 10, 0, 0x2A)); // slt t2, t0, t1
  u32 const branch_pc = pos;
  u32 const loop = base;
  emit(encode_i(0x05, 10, 0,
                ((loop - (branch_pc + 4u)) >> 2) & 0xFFFFu)); // bne t2,zero
  emit(0);
  emit(encode_j(0x02, exit_pc)); // j exit
  emit(0);

  bus_write32(bus, func + 0, encode_i(0x09, 16, 16, 1)); // addiu s0, s0, 1
  bus_write32(bus, func + 4, encode_r(31, 0, 0, 0, 0x08)); // jr ra
  bus_write32(bus, func + 8, 0);
  bus_write32(bus, exit_pc + 0, encode_j(0x02, exit_pc));
  bus_write32(bus, exit_pc + 4, 0);

  u32 watch_pc = exit_pc;
  CpuWatch watch{&watch_pc, 1, nullptr};
  auto run_jit_to_watch = [&]() {
    reset_cpu_for_program(machine, base);
    CpuRunStop stop =
        cpu_run_until(&machine->cpu, bus, cache, 4'000'000, watch);
    check(stop == CpuRunStop::WatchPc, "two-way chain reaches watch");
    return (Cpu)machine->cpu;
  };
  auto run_steps_to_watch = [&]() {
    reset_cpu_for_program(machine, base);
    u32 guard = 0;
    while (machine->cpu.pc != exit_pc && guard++ < 200000) {
      cpu_step(&machine->cpu, bus);
    }
    check(machine->cpu.pc == exit_pc, "two-way reference reaches watch");
    return (Cpu)machine->cpu;
  };

  Cpu jit_cpu = run_jit_to_watch();
  CachedBlock* func_block = code_cache_lookup(cache, bus, func, nullptr, 0);
  check(func_block != nullptr, "two-way function block cached");
  u32 const ret1 = call1 + 8u;
  u32 const ret2 = call2 + 8u;
  bool const pair_matches =
      (func_block->jit_next_pc == ret1 && func_block->jit_next_pc2 == ret2) ||
      (func_block->jit_next_pc == ret2 && func_block->jit_next_pc2 == ret1);
  check(pair_matches && func_block->jit_next_block != nullptr &&
            func_block->jit_next_block2 != nullptr,
        "two-way successor cache retained both call sites");
  Cpu ref_cpu = run_steps_to_watch();
  check_cpu_same(&jit_cpu, &ref_cpu, "two-way chain matches single-step");
  check(jit_cpu.gpr[16] == 100u, "two-way chain calls both sites");

  // Patching the function changes its words and advances the code
  // generation; a stale cached successor must not execute old code.
  bus_write32(bus, func + 0, encode_i(0x09, 16, 16, 2)); // addiu s0, s0, 2
  bus->code_generation++;
  Cpu patched_jit = run_jit_to_watch();
  Cpu patched_ref = run_steps_to_watch();
  check_cpu_same(&patched_jit, &patched_ref,
                 "patched two-way target matches single-step");
  check(patched_jit.gpr[16] == 200u,
        "two-way chain executes patched function");

  // A mapping change clears successor links and the shared return stack.
  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(func_block->jit_next_pc == 0 && func_block->jit_next_pc2 == 0 &&
            func_block->jit_next_block == nullptr &&
            func_block->jit_next_block2 == nullptr &&
            cache->jit_ras_top == 0,
        "mapping change clears successor and return caches");

  Cpu mapped_jit = run_jit_to_watch();
  Cpu mapped_ref = run_steps_to_watch();
  check_cpu_same(&mapped_jit, &mapped_ref,
                 "mapped two-way chain matches single-step");

  arena_destroy(arena);
}

static void test_jit_chain_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "chain differential JIT created");

  // Two-block loop: the first block runs the loop body, the second holds the
  // exit jump and the self-loop the run stops at.
  u32 pc = 0x00110000;
  u32 exit_pc = pc + 0x24;
  bus_write32(bus, pc + 0x00, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, pc + 0x04, 0x24090064); // addiu t1, zero, 100
  bus_write32(bus, pc + 0x08, 0x25080001); // addiu t0, t0, 1
  bus_write32(bus, pc + 0x0C, 0xAC080180); // sw t0, 0x180(zero)
  bus_write32(bus, pc + 0x10, 0x0109502A); // slt t2, t0, t1
  bus_write32(bus, pc + 0x14, 0x1540FFFC); // bne t2, zero, loop
  bus_write32(bus, pc + 0x18, 0);          // delay slot
  bus_write32(bus, pc + 0x1C,
              0x08000000u | ((exit_pc >> 2) & 0x03FFFFFFu)); // j exit
  bus_write32(bus, pc + 0x20, 0);                            // delay slot
  bus_write32(bus, exit_pc + 0, 0x08000000u | ((exit_pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, exit_pc + 4, 0);

  u32 watch_pc = exit_pc;
  CpuWatch watch{&watch_pc, 1, nullptr};
  reset_cpu_for_program(machine, pc);
  CpuRunStop stop = cpu_run_until(&machine->cpu, bus, cache, 1'000'000, watch);
  check(stop == CpuRunStop::WatchPc,
        "chain differential stops at the watch pc");
  Cpu jit_cpu = machine->cpu;
  u32 stored = bus_read32(bus, 0x00000180);

  reset_cpu_for_program(machine, pc);
  while (machine->cpu.pc != exit_pc) {
    cpu_step(&machine->cpu, bus);
  }
  check_cpu_same(&jit_cpu, &machine->cpu, "chained blocks match single-step");
  check(stored == 100u, "chained loop runs every iteration");

  arena_destroy(arena);
}

static void test_scratchpad_fastmem() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  if (bus->fastmem_base != nullptr) {
    cache->jit = jit_create(machine->persistent);
    check(cache->jit != nullptr, "scratchpad fastmem JIT created");

    u32 const pc = 0x00130000;
    bus_write32(bus, pc + 0, encode_i(0x0F, 0, 8, 0x1F80));  // lui t0
    bus_write32(bus, pc + 4, encode_i(0x0F, 0, 9, 0x1122));  // lui t1
    bus_write32(bus, pc + 8, encode_i(0x0D, 9, 9, 0x3344));  // ori t1
    bus_write32(bus, pc + 12, encode_i(0x2B, 8, 9, 0x10));   // sw t1,16(t0)
    bus_write32(bus, pc + 16, encode_i(0x23, 8, 10, 0x10));  // lw t2,16(t0)
    bus_write32(bus, pc + 20, encode_i(0x24, 8, 11, 0x10));  // lbu t3
    bus_write32(bus, pc + 24, encode_i(0x21, 8, 12, 0x12));  // lh t4
    bus_write32(bus, pc + 28, encode_i(0x25, 8, 13, 0x12));  // lhu t5
    bus_write32(bus, pc + 32, encode_i(0x0F, 0, 14, 0x9F80)); // lui t6
    bus_write32(bus, pc + 36, encode_i(0x23, 14, 15, 0x10)); // lw t7 KSEG0
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "scratchpad block built");
    u64 const patches_before = jit_patch_count(cache->jit);
    check_jit_block(machine, block, pc, "scratchpad fast path matches");
    check(jit_patch_count(cache->jit) > patches_before,
          "scratchpad first access patches to the direct stub");
    check(machine->cpu.gpr[10] == 0x11223344u, "scratchpad word load");
    check(machine->cpu.gpr[11] == 0x44u, "scratchpad unsigned byte load");
    check(machine->cpu.gpr[12] == 0x1122u, "scratchpad halfword load");
    check(machine->cpu.gpr[13] == 0x1122u,
          "scratchpad unsigned halfword load");
    check(machine->cpu.gpr[15] == 0x11223344u,
          "KSEG0 scratchpad alias load");
    check(bus_read32(bus, 0x1F800010u) == 0x11223344u,
          "scratchpad store reached checked path");
    check(bus_read32(bus, 0x9F800010u) == 0x11223344u,
          "scratchpad KSEG0 alias sees same bytes");

    // Store through the KSEG0 alias and observe through KUSEG.
    u32 const pc2 = 0x00130100;
    bus_write32(bus, pc2 + 0, encode_i(0x0F, 0, 8, 0x9F80)); // lui t0
    bus_write32(bus, pc2 + 4, encode_i(0x09, 0, 9, 0x55));   // addiu t1
    bus_write32(bus, pc2 + 8, encode_i(0x28, 8, 9, 0x20));   // sb t1,32(t0)
    bus_write32(bus, pc2 + 12, encode_i(0x0F, 0, 10, 0x1F80)); // lui t2
    bus_write32(bus, pc2 + 16, encode_i(0x24, 10, 11, 0x20)); // lbu t3
    block = code_cache_lookup(cache, bus, pc2, nullptr, 0);
    check(block != nullptr, "KSEG0 scratchpad block built");
    check_jit_block(machine, block, pc2, "KSEG0 scratchpad write matches");
    check((bus_read32(bus, 0x1F800020u) & 0xFFu) == 0x55u,
          "KSEG0 scratchpad store visible through KUSEG");

    // The invalid tail and KSEG1 aliases remain bus faults.
    u32 const tail_pc = 0x00130200;
    bus_write32(bus, tail_pc + 0, encode_i(0x0F, 0, 8, 0x1F80));
    bus_write32(bus, tail_pc + 4, encode_i(0x0D, 8, 8, 0x400));
    bus_write32(bus, tail_pc + 8, encode_i(0x23, 8, 9, 0));
    block = code_cache_lookup(cache, bus, tail_pc, nullptr, 0);
    check(block != nullptr, "scratchpad tail block built");
    check_jit_block(machine, block, tail_pc, "scratchpad tail faults");
    check((machine->cpu.cop0[COP0_CAUSE] & 0x7Cu) == (EXC_DBE << 2),
          "scratchpad tail raises DBE");

    u32 const kseg1_pc = 0x00130240;
    bus_write32(bus, kseg1_pc + 0, encode_i(0x0F, 0, 8, 0xBF80));
    bus_write32(bus, kseg1_pc + 4, encode_i(0x23, 8, 9, 0));
    block = code_cache_lookup(cache, bus, kseg1_pc, nullptr, 0);
    check(block != nullptr, "scratchpad KSEG1 block built");
    check_jit_block(machine, block, kseg1_pc, "scratchpad KSEG1 faults");
    check((machine->cpu.cop0[COP0_CAUSE] & 0x7Cu) == (EXC_DBE << 2),
          "scratchpad KSEG1 raises DBE");
  }

  // Fastmem off still serves scratchpad through the checked path.
  Arena* checked_arena = arena_create(64 << 20);
  Machine* checked = machine_create(checked_arena, MachineConfig{
      .fastmem = false,
  });
  Bus* cbus = &checked->bus;
  CodeCache* ccache = &checked->cache;
  check(cbus->fastmem_base == nullptr, "checked scratchpad has no window");
  ccache->jit = jit_create(checked->persistent);
  check(ccache->jit != nullptr, "checked scratchpad JIT created");
  u32 const cpc = 0x00130300;
  bus_write32(cbus, cpc + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(cbus, cpc + 4, encode_i(0x09, 0, 9, 0x55));
  bus_write32(cbus, cpc + 8, encode_i(0x28, 8, 9, 0x30));
  bus_write32(cbus, cpc + 12, encode_i(0x24, 8, 10, 0x30));
  CachedBlock* cblock = code_cache_lookup(ccache, cbus, cpc, nullptr, 0);
  check(cblock != nullptr, "checked scratchpad block built");
  check_jit_block(checked, cblock, cpc, "checked scratchpad fallback matches");
  check(cbus->scratch[0x30] == 0x55, "checked scratchpad write");
  arena_destroy(checked_arena);
  arena_destroy(arena);
}

static void test_jit_slow_access_continuation() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "slow-access continuation JIT created");
  bus_write16(bus, 0x1F801074u, 0x0234u); // I_MASK readable slow register
  bus->immediate = false;

  // Slow MMIO load with a dependent successor (load-delay mode).
  u32 const pc_delay = 0x00131000;
  bus_write32(bus, pc_delay + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(bus, pc_delay + 4, encode_i(0x0D, 8, 8, 0x1074));
  bus_write32(bus, pc_delay + 8, encode_i(0x23, 8, 9, 0));
  bus_write32(bus, pc_delay + 12, encode_r(9, 9, 10, 0, 0x21)); // addu t2,t1,t1
  bus_write32(bus, pc_delay + 16, encode_i(0x09, 0, 11, 5));
  CachedBlock* block =
      code_cache_lookup(cache, bus, pc_delay, nullptr, 0);
  check(block != nullptr, "slow MMIO delayed load block built");
  check_jit_block(machine, block, pc_delay,
                  "slow MMIO delayed load continues");
  check(machine->cpu.gpr[9] == 0x234u &&
            machine->cpu.gpr[10] == 0u &&
            machine->cpu.gpr[11] == 5u,
        "slow MMIO delayed load commits after the delay slot");

  // Slow MMIO load whose successor does not read the result (immediate mode),
  // followed by a later dependent use.
  u32 const pc_imm = 0x00131040;
  bus_write32(bus, pc_imm + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(bus, pc_imm + 4, encode_i(0x0D, 8, 8, 0x1074));
  bus_write32(bus, pc_imm + 8, encode_i(0x23, 8, 9, 0));
  bus_write32(bus, pc_imm + 12, encode_i(0x09, 0, 11, 7));
  bus_write32(bus, pc_imm + 16, encode_r(9, 9, 10, 0, 0x21));
  block = code_cache_lookup(cache, bus, pc_imm, nullptr, 0);
  check(block != nullptr, "slow MMIO immediate load block built");
  check_jit_block(machine, block, pc_imm,
                  "slow MMIO immediate load continues");
  check(machine->cpu.gpr[9] == 0x234u &&
            machine->cpu.gpr[10] == 0x468u &&
            machine->cpu.gpr[11] == 7u,
        "slow MMIO immediate load cached and reused");

  // A non-immediate GPU store continues into the following instruction.
  u32 const pc_gpu = 0x00131080;
  bus_write32(bus, pc_gpu + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(bus, pc_gpu + 4, encode_i(0x0D, 8, 8, 0x1810));
  bus_write32(bus, pc_gpu + 8, encode_i(0x0F, 0, 9, 0x0400));
  bus_write32(bus, pc_gpu + 12, encode_i(0x0D, 9, 9, 0x0003));
  bus_write32(bus, pc_gpu + 16, encode_i(0x2B, 8, 9, 4)); // sw to GP1
  bus_write32(bus, pc_gpu + 20, encode_i(0x09, 0, 10, 0x77));
  block = code_cache_lookup(cache, bus, pc_gpu, nullptr, 0);
  check(block != nullptr, "GPU store continuation block built");
  check_jit_block(machine, block, pc_gpu, "GPU GP1 write continues block");
  check(machine->gpu.dma_direction == 3 && machine->cpu.gpr[10] == 0x77 &&
            !bus->immediate,
        "GPU GP1 write updated state without immediate boundary");

  // A GPU GP0(1Fh) write raises IRQ1 and keeps the scheduler boundary.
  u32 const pc_irq = 0x001310C0;
  bus_write32(bus, pc_irq + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(bus, pc_irq + 4, encode_i(0x0D, 8, 8, 0x1810));
  bus_write32(bus, pc_irq + 8, encode_i(0x0F, 0, 9, 0x1F00));
  bus_write32(bus, pc_irq + 12, encode_i(0x2B, 8, 9, 0)); // GP0 1Fh
  bus_write32(bus, pc_irq + 16, encode_i(0x09, 0, 10, 0x77));
  block = code_cache_lookup(cache, bus, pc_irq, nullptr, 0);
  check(block != nullptr, "GPU irq boundary block built");
  check_jit_block(machine, block, pc_irq,
                  "GPU GP0(1F) write stops at boundary");
  check((machine->interrupts.status & (1u << INTERRUPTS_IRQ_GPU)) != 0 &&
            machine->cpu.gpr[10] == 0,
        "GPU GP0(1F) latches IRQ1 and exits before next op");

  // A slow BIOS store completes and continues to the following instruction.
  u32 const pc_bios_store = 0x00131100;
  bus_write32(bus, pc_bios_store + 0, encode_i(0x0F, 0, 8, 0x1FC0));
  bus_write32(bus, pc_bios_store + 4, encode_i(0x09, 0, 9, 0x1111));
  bus_write32(bus, pc_bios_store + 8, encode_i(0x2B, 8, 9, 0));
  bus_write32(bus, pc_bios_store + 12, encode_i(0x09, 0, 10, 0x77));
  block = code_cache_lookup(cache, bus, pc_bios_store, nullptr, 0);
  check(block != nullptr, "BIOS store continuation block built");
  check_jit_block(machine, block, pc_bios_store,
                  "BIOS store continuation matches");
  check(machine->cpu.gpr[10] == 0x77, "BIOS store continues block");

  // A branch delay slot performing a slow load must leave pc at the target
  // and still match the block interpreter's exit state.
  u32 const pc_slot = 0x00131140;
  bus_write32(bus, pc_slot + 0, encode_i(0x0F, 0, 25, 0x1F80)); // lui t9
  bus_write32(bus, pc_slot + 4, encode_i(0x0D, 25, 25, 0x1074)); // ori t9
  bus_write32(bus, pc_slot + 8, encode_i(0x09, 0, 24, 1));       // addiu t8
  bus_write32(bus, pc_slot + 12, encode_i(0x05, 24, 0, 2));      // bne t8,0,+2
  bus_write32(bus, pc_slot + 16, encode_i(0x23, 25, 9, 0));      // lw t1 delay
  bus_write32(bus, pc_slot + 20, encode_i(0x09, 0, 10, 99));
  bus_write32(bus, pc_slot + 24, encode_i(0x09, 0, 11, 7));
  block = code_cache_lookup(cache, bus, pc_slot, nullptr, 0);
  check(block != nullptr, "slow delay-slot block built");
  check_jit_block(machine, block, pc_slot,
                  "slow delay-slot load matches interpreter");
  check(machine->cpu.pending_load.valid &&
            machine->cpu.pending_load.reg == 9 &&
            machine->cpu.pending_load.value == 0x234u &&
            machine->cpu.pc == pc_slot + 24,
        "slow delay-slot load leaves pending value and branch target");

  arena_destroy(arena);
}

static void test_jit_many_slow_pcs() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "many-slow-pc JIT created");
  bus_write16(bus, 0x1F801074u, 0x0234u);
  bus->immediate = false;

  u32 last_pc = 0;
  for (u32 i = 0; i < 70; i++) {
    u32 pc = 0x00140000u + i * 0x40u;
    bus_write32(bus, pc + 0, encode_i(0x0F, 0, 8, 0x1F80));
    bus_write32(bus, pc + 4, encode_i(0x0D, 8, 8, 0x1074));
    bus_write32(bus, pc + 8, encode_i(0x23, 8, 9, 0));
    bus_write32(bus, pc + 12, 0);
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "many-slow-pc block built");
    void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(entry != nullptr, "many-slow-pc block compiled");
    u32 cycles = 0;
    run_jit_entry_once(machine, entry, pc, &cycles);
    check(machine->cpu.gpr[9] == 0x234u, "many-slow-pc load value");
    last_pc = pc;
  }
  u64 const patches = jit_patch_count(cache->jit);
  check(patches >= 70, "many slow PCs patched distinct callsites");
  // Recompiling after a code-generation change keeps using the slow set
  // without refaulting.
  bus->code_generation++;
  CachedBlock* rebuilt = code_cache_lookup(cache, bus, last_pc, nullptr, 0);
  check(rebuilt != nullptr, "rebuilt slow-PC block available");
  void* entry = cache->jit->compile(cache->jit->ctx, bus, rebuilt);
  check(entry != nullptr, "rebuilt slow-PC block compiled");
  u32 cycles = 0;
  run_jit_entry_once(machine, entry, last_pc, &cycles);
  check(jit_patch_count(cache->jit) == patches,
        "slow-PC set prevents refault after rebuild");
  arena_destroy(arena);
}
#endif

static void test_jit_helper_chain_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "helper chain JIT created");

  // The loop body contains two non-inlined helpers (multu and mflo), so every
  // iteration crosses the cycle sync and then chains back through the block
  // end. The exit jump is a separate block.
  u32 pc = 0x00120000;
  u32 exit_pc = pc + 0x2C;
  bus_write32(bus, pc + 0x00, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, pc + 0x04, 0x24090064); // addiu t1, zero, 100
  bus_write32(bus, pc + 0x08, 0x25080001); // addiu t0, t0, 1
  bus_write32(bus, pc + 0x0C, 0x01090019); // multu t0, t1
  bus_write32(bus, pc + 0x10, 0x00005012); // mflo t2
  bus_write32(bus, pc + 0x14, 0xAC0A0180); // sw t2, 0x180(zero)
  bus_write32(bus, pc + 0x18, 0x0109582A); // slt t3, t0, t1
  bus_write32(bus, pc + 0x1C, 0x1560FFFA); // bne t3, zero, loop
  bus_write32(bus, pc + 0x20, 0);          // delay slot
  bus_write32(bus, pc + 0x24,
              0x08000000u | ((exit_pc >> 2) & 0x03FFFFFFu)); // j exit
  bus_write32(bus, pc + 0x28, 0);                            // delay slot
  bus_write32(bus, exit_pc + 0, 0x08000000u | ((exit_pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, exit_pc + 4, 0);

  u32 watch_pc = exit_pc;
  CpuWatch watch{&watch_pc, 1, nullptr};
  reset_cpu_for_program(machine, pc);
  CpuRunStop stop = cpu_run_until(&machine->cpu, bus, cache, 1'000'000, watch);
  check(stop == CpuRunStop::WatchPc, "helper chain stops at the watch pc");
  Cpu jit_cpu = machine->cpu;
  u32 stored = bus_read32(bus, 0x00000180);

  reset_cpu_for_program(machine, pc);
  while (machine->cpu.pc != exit_pc) {
    cpu_step(&machine->cpu, bus);
  }
  check_cpu_same(&jit_cpu, &machine->cpu,
                 "helper chained blocks match single-step");
  check(stored == 10000u, "helper chained loop runs every iteration");

  arena_destroy(arena);
}

static void test_jit_cop0_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "COp0 differential JIT created");

  auto run_case = [&](u32 pc, u32 sr, u32 cause, char const* label) {
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, label);
    void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(entry != nullptr, label);
    auto prepare = [&]() {
      reset_cpu_for_program(machine, pc);
      machine->cpu.cop0[COP0_SR] = sr;
      machine->cpu.cop0[COP0_CAUSE] = cause;
      machine->cpu.irq_pending = 0;
    };
    prepare();
    cache->jit->bind(cache->jit->ctx, bus);
    u32 const jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
        &machine->cpu, bus, cache, 0);
    cache->jit->unbind(cache->jit->ctx);
    Cpu const jit_cpu = machine->cpu;
    prepare();
    u32 const block_cycles = cpu_run_block(&machine->cpu, bus, block);
    check_cpu_same(&jit_cpu, &machine->cpu, label);
    check(jit_cycles == block_cycles, label);
  };

  u32 const cause_pc = 0x00180000;
  bus_write32(bus, cause_pc + 0, 0x3C08FFFF);  // lui t0, 0xFFFF
  bus_write32(bus, cause_pc + 4, 0x3508FFFF);  // ori t0, t0, 0xFFFF
  bus_write32(bus, cause_pc + 8, 0x40886800);  // mtc0 t0, CAUSE
  bus_write32(bus, cause_pc + 12, 0x40096800); // mfc0 t1, CAUSE
  bus_write32(bus, cause_pc + 16,
              0x08000000u | ((cause_pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, cause_pc + 20, 0);
  run_case(cause_pc, SR_IEC | CAUSE_IP0 | CAUSE_IP2, 0u,
           "COp0 cause writable bits match");
  check(machine->cpu.gpr[9] == (CAUSE_IP0 | CAUSE_IP1),
        "COp0 CAUSE write masks pending lines");
  check(machine->cpu.irq_pending == CAUSE_IP0,
        "COp0 CAUSE write refreshes irq_pending");

  u32 const prid_pc = 0x00180080;
  bus_write32(bus, prid_pc + 0, 0x400A7800); // mfc0 t2, PRID
  bus_write32(bus, prid_pc + 4,
              0x08000000u | ((prid_pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, prid_pc + 8, 0);
  run_case(prid_pc, 0, 0, "COp0 PRID constant matches");
  check(machine->cpu.gpr[10] == CPU_PRID_VALUE, "COp0 PRID constant value");

  u32 const sr_pc = 0x00180100;
  bus_write32(bus, sr_pc + 0, 0x24080101); // addiu t0, zero, 0x101
  bus_write32(bus, sr_pc + 4, 0x40886000); // mtc0 t0, SR
  run_case(sr_pc, 0, CAUSE_IP0 | CAUSE_IP2, "COp0 SR write matches");
  check(machine->cpu.cop0[COP0_SR] == 0x101u, "COp0 SR write value");
  check(machine->cpu.irq_pending == CAUSE_IP0,
        "COp0 SR write refreshes irq_pending");

  u32 const rfe_pc = 0x00180140;
  bus_write32(bus, rfe_pc, 0x42000010); // rfe
  run_case(rfe_pc, 0x105, CAUSE_IP0, "COp0 RFE matches");
  check(machine->cpu.cop0[COP0_SR] == 0x101u, "COp0 RFE shifts SR bits");
  check(machine->cpu.irq_pending == CAUSE_IP0,
        "COp0 RFE refreshes irq_pending");

  arena_destroy(arena);
}

static void test_jit_mixed_codegen_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00150000;
  bus_write32(bus, pc + 0, 0x24080100);   // addiu t0, zero, 0x100
  bus_write32(bus, pc + 4, 0x24090023);   // addiu t1, zero, 0x23
  bus_write32(bus, pc + 8, 0x01095020);   // add t2, t0, t1
  bus_write32(bus, pc + 12, 0x01495822);  // sub t3, t2, t1
  bus_write32(bus, pc + 16, 0x216C0007);  // addi t4, t3, 7
  bus_write32(bus, pc + 20, 0x408C4000);  // mtc0 t4, BADVADDR
  bus_write32(bus, pc + 24, 0x400D4000);  // mfc0 t5, BADVADDR
  bus_write32(bus, pc + 28, 0x40127800);  // mfc0 s2, PRID
  bus_write32(bus, pc + 32, 0x01090018);  // mult t0, t1
  bus_write32(bus, pc + 36, 0x00007812);  // mflo t7
  bus_write32(bus, pc + 40, 0x0109001B);  // divu t0, t1
  bus_write32(bus, pc + 44, 0x00008010);  // mfhi s0
  bus_write32(bus, pc + 48, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, pc + 52, 0);
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 14,
        "mixed codegen differential block built");
  check_jit_block(machine, block, pc, "mixed codegen JIT matches interpreter");
  check(machine->cpu.gpr[18] == CPU_PRID_VALUE,
        "mixed codegen PRID constant matches");

  arena_destroy(arena);
}

static void test_jit_muldiv_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "muldiv JIT created");

  u32 pc = 0x00140000;
  bus_write32(bus, pc + 0x00, 0x24080064); // addiu t0, zero, 100
  bus_write32(bus, pc + 0x04, 0x24090064); // addiu t1, zero, 100
  bus_write32(bus, pc + 0x08, 0x01090019); // multu t0, t1
  bus_write32(bus, pc + 0x0C, 0x00005012); // mflo t2
  bus_write32(bus, pc + 0x10, 0xAC0A0180); // sw t2, 0x180(zero)

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count >= 5, "muldiv block built");
  check_jit_block(machine, block, pc, "jit muldiv block matches");
  check(machine->cpu.lo == 10000u, "jit muldiv lo value");

  // Thresholds, signed magnitudes, divide-by-zero, and INT_MIN/-1 must match
  // both the interpreter and the documented helper behavior.
  u32 case_index = 0;
  auto run_case = [&](u32 kind, u32 rs, u32 rt) {
    u32 case_pc = 0x00170000u + case_index * 0x40u;
    u32 label_index = case_index;
    case_index++;
    u32 pos = case_pc;
    emit_test_load_imm(bus, &pos, 8, rs);
    emit_test_load_imm(bus, &pos, 9, rt);
    u32 inst = 0;
    switch (kind) {
    case 0:
      inst = encode_r(8, 9, 0, 0, 0x18); // mult
      break;
    case 1:
      inst = encode_r(8, 9, 0, 0, 0x19); // multu
      break;
    case 2:
      inst = encode_r(8, 9, 0, 0, 0x1A); // div
      break;
    case 3:
      inst = encode_r(8, 9, 0, 0, 0x1B); // divu
      break;
    default:
      NOTREACHED();
      break;
    }
    bus_write32(bus, pos, inst);
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((case_pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    CachedBlock* case_block =
        code_cache_lookup(cache, bus, case_pc, nullptr, 0);
    check(case_block != nullptr, "muldiv matrix block built");
    char label[64];
    std::snprintf(label, sizeof(label), "muldiv matrix %u", label_index);
    check_jit_block(machine, case_block, case_pc, label);
    // The block tail's jump and delay-slot nop each add one fetch cycle after
    // the multiply/divide's ready time is stamped.
    u64 const ready_base = machine->cpu.cycles_total - 2u;
    u32 expected_lo = 0;
    u32 expected_hi = 0;
    if (kind == 0) {
      s64 const value = (s64)(s32)rs * (s64)(s32)rt;
      expected_lo = (u32)(u64)value;
      expected_hi = (u32)((u64)value >> 32);
      u32 const magnitude = (s32)rs < 0 ? (u32)(-(s64)(s32)rs) : rs;
      u32 const latency = magnitude <= 0x7FFu      ? 6u
                          : magnitude <= 0xFFFFFu ? 9u
                                                  : 13u;
      check(machine->cpu.muldiv_ready == ready_base + latency,
            "mult latency boundary");
    } else if (kind == 1) {
      u64 const value = (u64)rs * (u64)rt;
      expected_lo = (u32)value;
      expected_hi = (u32)(value >> 32);
      u32 const latency = rs <= 0x7FFu      ? 6u
                          : rs <= 0xFFFFFu ? 9u
                                           : 13u;
      check(machine->cpu.muldiv_ready == ready_base + latency,
            "multu latency boundary");
    } else if (kind == 2) {
      s32 const numerator = (s32)rs;
      s32 const denominator = (s32)rt;
      if (denominator == 0) {
        expected_lo = numerator < 0 ? 1u : 0xFFFFFFFFu;
        expected_hi = (u32)numerator;
      } else if (numerator == (s32)0x80000000 && denominator == -1) {
        expected_lo = 0x80000000u;
        expected_hi = 0;
      } else {
        expected_lo = (u32)(numerator / denominator);
        expected_hi = (u32)(numerator % denominator);
      }
      check(machine->cpu.muldiv_ready == ready_base + 36u,
            "div latency boundary");
    } else {
      if (rt == 0) {
        expected_lo = 0xFFFFFFFFu;
        expected_hi = rs;
      } else {
        expected_lo = rs / rt;
        expected_hi = rs % rt;
      }
      check(machine->cpu.muldiv_ready == ready_base + 36u,
            "divu latency boundary");
    }
    check(machine->cpu.lo == expected_lo &&
              machine->cpu.hi == expected_hi,
          "muldiv result matches reference");
  };

  u32 const mult_mags[] = {
      0u,          1u,          2u,          0x7FFu,      0x800u,
      0xFFFFFu,    0x100000u,   0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu,
      0xFFFFF001u, 0x00000400u,
  };
  for (u32 i = 0; i < countof(mult_mags); i++) {
    u32 const rs = mult_mags[i];
    u32 const rt = (i & 1u) == 0 ? 0x12345u : 0xFFFF0001u;
    run_case(0, rs, rt);
    run_case(1, rs, rt);
  }
  struct Pair {
    u32 rs;
    u32 rt;
  };
  Pair const div_pairs[] = {
      {0u, 0u},          {5u, 0u},          {0xFFFFFFFBu, 0u},
      {0u, 1u},          {7u, 3u},          {0xFFFFFFF9u, 3u},
      {7u, 0xFFFFFFFDu}, {0xFFFFFFF9u, 0xFFFFFFFDu},
      {0x80000000u, 0xFFFFFFFFu}, {0x80000000u, 1u},
      {0x7FFFFFFFu, 0xFFFFFFFFu}, {0x80000001u, 0xFFFFFFFFu},
      {0xFFFFFFFFu, 2u}, {1u, 0xFFFFFFFEu},
  };
  for (u32 i = 0; i < countof(div_pairs); i++) {
    run_case(2, div_pairs[i].rs, div_pairs[i].rt);
    run_case(3, div_pairs[i].rs, div_pairs[i].rt);
  }
  for (u32 i = 0; i < 16; i++) {
    u32 const rs = 0x9E3779B9u * (i + 1u);
    u32 const rt = (i & 3u) == 0 ? 0u : 0x85EBCA6Bu * (i + 3u);
    run_case(0, rs, rt);
    run_case(1, rs, rt);
    run_case(2, rs, rt);
    run_case(3, rs, rt);
  }

  arena_destroy(arena);
}

static void test_bios_block_differential() {
  Arena* arena = arena_create(64 << 20);
  MachineConfig config{
      .fastmem = false,
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "BIOS block JIT created");

  u32 const kseg1 = 0xBFC00000u;
  u32 const kseg0 = 0x9FC00000u;
  u32 const words[] = {
      0x24080003,                                 // addiu t0, zero, 3
      0x24090004,                                 // addiu t1, zero, 4
      0x01095021,                                 // addu t2, t0, t1
      0x08000000u | ((kseg1 >> 2) & 0x03FFFFFFu), // j kseg1
      0x00000000,                                 // delay slot
  };
  mem_copy(bus->bios, words, (iz)sizeof(words));

  check(!bus_fetch_is_ram(bus, kseg1), "KSEG1 BIOS is not RAM");
  check(bus_fetch_is_bios(bus, kseg1), "KSEG1 BIOS is classified as BIOS");
  check(bus_fetch_is_cacheable(bus, kseg1), "KSEG1 BIOS is cacheable");
  check(bus_fetch_is_cacheable(bus, kseg0), "KSEG0 BIOS is cacheable");
  check(bus_fetch_is_cacheable(bus, 0x00000000u), "low RAM is cacheable");
  check(bus_fetch_is_low_ram(bus, 0x00000000u), "low RAM is classified");
  check(!bus_fetch_is_low_ram(bus, 0x00010000u),
        "RAM above 64 KiB is not low RAM");
  check(!bus_fetch_is_cacheable(bus, BUS_SCRATCH_BASE),
        "scratchpad is not cacheable");
  check(!bus_fetch_is_cacheable(bus, 0x1F801810u), "I/O is not cacheable");

  CachedBlock* block = code_cache_lookup(cache, bus, kseg1, nullptr, 0);
  check(block != nullptr && block->count == 5, "KSEG1 BIOS block built");
  check(block->ops[0].fetch_cycles == 27, "KSEG1 BIOS fetch cost is 27");
  check_jit_block(machine, block, kseg1, "KSEG1 BIOS block matches");

  CachedBlock* alias = code_cache_lookup(cache, bus, kseg0, nullptr, 0);
  check(alias != nullptr && alias->pc == kseg0,
        "KSEG0 BIOS alias has its own block");
  check(alias->ops[0].fetch_cycles == 1, "KSEG0 BIOS fetch is cached");
  check_jit_block(machine, alias, kseg0, "KSEG0 BIOS block matches");

  arena_destroy(arena);
}

static void test_low_ram_block_invalidation() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00002000;
  bus_write32(bus, pc + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, pc + 4, 0x24090002); // addiu t1, zero, 2
  for (u32 i = 2; i < 6; i++) {
    bus_write32(bus, pc + i * 4, 0);
  }
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && (block->flags & BLOCK_FLAG_LOW_RAM) != 0,
        "low RAM block cached");
  check(block->count >= 2, "low RAM block holds the code");

  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 1u && machine->cpu.gpr[9] == 2u,
        "low RAM block executes");

  // The kernel patches handlers in low RAM without a cache flush: a store to
  // the cached words must invalidate them on the next lookup.
  bus_write32(bus, pc, 0x24080005); // addiu t0, zero, 5
  CachedBlock* patched = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(patched != nullptr && (BlockOp)patched->ops[0].id == BlockOp::Addiu &&
            patched->ops[0].aux == 5,
        "low RAM store invalidates cached block");
  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, patched);
  check(machine->cpu.gpr[8] == 5u, "patched low RAM block executes new word");

  // The same physical words are reached through the 2 MiB RAM mirror alias.
  bus_write32(bus, 0x80202004u, 0x24090007); // addiu t1, zero, 7
  CachedBlock* mirrored = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(mirrored != nullptr && (BlockOp)mirrored->ops[1].id == BlockOp::Addiu &&
            mirrored->ops[1].aux == 7,
        "low RAM mirror store invalidates cached block");
  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, mirrored);
  check(machine->cpu.gpr[8] == 5u && machine->cpu.gpr[9] == 7u,
        "mirror-patched low RAM block executes");

  // A write to unrelated RAM leaves the block reusable.
  bus_write32(bus, 0x00004000u, 0x12345678u);
  CachedBlock* reused = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(reused == mirrored && reused->ops[1].aux == 7,
        "unrelated RAM write keeps low RAM block cached");

#if SLOP_ENABLE_JIT
  check_jit_block(machine, mirrored, pc, "low RAM block JIT matches");
  bus_write32(bus, pc, 0x24080009); // addiu t0, zero, 9
  CachedBlock* patched_jit = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(patched_jit != nullptr && patched_jit->jit_entry == nullptr,
        "low RAM patch retires compiled block");
  check_jit_block(machine, patched_jit, pc, "patched low RAM JIT matches");
  check(machine->cpu.gpr[8] == 9u, "patched low RAM JIT executes new word");
#endif

  arena_destroy(arena);
}

static void test_jit_low_ram_tracking() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "low-RAM tracking JIT created");
  check(bus->window != nullptr && bus->fastmem_base != nullptr,
        "low-RAM tracking requires the guest window");

  u32 const main_pc = 0x00190000u;
  u32 const helper_pc = 0x00002000u;
  u32 const exit_pc = main_pc + 0x80u;
  u32 pos = main_pc;
  auto emit = [&](u32 word) {
    bus_write32(bus, pos, word);
    pos += 4;
  };
  u32 const loop = pos;
  emit(encode_i(0x09, 8, 8, 1));  // addiu t0, t0, 1
  emit(encode_i(0x09, 0, 9, 20)); // addiu t1, zero, 20
  emit(encode_j(0x03, helper_pc)); // jal helper
  emit(0);
  emit(encode_r(8, 9, 10, 0, 0x2A)); // slt t2, t0, t1
  u32 const branch_pc = pos;
  emit(encode_i(0x05, 10, 0,
                ((loop - (branch_pc + 4u)) >> 2) & 0xFFFFu)); // bne
  emit(0);
  emit(encode_j(0x02, exit_pc));
  emit(0);
  bus_write32(bus, helper_pc + 0, encode_i(0x09, 16, 16, 1)); // addiu s0,s0,1
  bus_write32(bus, helper_pc + 4, encode_r(31, 0, 0, 0, 0x08)); // jr ra
  bus_write32(bus, helper_pc + 8, 0);
  bus_write32(bus, exit_pc + 0, encode_j(0x02, exit_pc));
  bus_write32(bus, exit_pc + 4, 0);
  check(bus_fetch_is_low_ram(bus, helper_pc), "helper is low RAM");

  u32 watch_pc = exit_pc;
  CpuWatch watch{&watch_pc, 1, nullptr};
  auto run_jit = [&]() {
    reset_cpu_for_program(machine, main_pc);
    CpuRunStop stop =
        cpu_run_until(&machine->cpu, bus, cache, 5'000'000, watch);
    check(stop == CpuRunStop::WatchPc, "low-RAM run reaches watch");
    return (Cpu)machine->cpu;
  };
  auto run_steps = [&]() {
    reset_cpu_for_program(machine, main_pc);
    u32 guard = 0;
    while (machine->cpu.pc != exit_pc && guard++ < 200000) {
      cpu_step(&machine->cpu, bus);
    }
    check(machine->cpu.pc == exit_pc, "low-RAM reference reaches watch");
    return (Cpu)machine->cpu;
  };

  Cpu jit_cpu = run_jit();
  check(bus->low_ram_protected && !bus->low_ram_dirty,
        "stable low RAM becomes protected");
  CachedBlock* helper =
      code_cache_lookup(cache, bus, helper_pc, nullptr, 0);
  check(helper != nullptr && (helper->flags & BLOCK_FLAG_LOW_RAM) != 0,
        "low-RAM helper cached");
  check(helper->jit_entry != nullptr && helper->jit_chain_entry != nullptr,
        "protected low-RAM helper is chainable");
  Cpu ref_cpu = run_steps();
  check_cpu_same(&jit_cpu, &ref_cpu, "stable low-RAM chain matches steps");
  check(jit_cpu.gpr[16] == 20u, "stable low-RAM helper ran");

  // A direct low-RAM patch faults through the protected view, drops the
  // chain entry, and retains word-comparison validation while dirty.
  u32 const generation = bus->low_ram_generation;
  bus_write32(bus, helper_pc + 0, encode_i(0x09, 16, 16, 5)); // addiu s0,s0,5
  check(!bus->low_ram_protected && bus->low_ram_dirty &&
            bus->low_ram_generation == generation + 1,
        "low-RAM patch drops protection and marks dirty");
  check(helper->jit_chain_entry == nullptr,
        "low-RAM patch clears chain entry");
  Cpu patched_jit = run_jit();
  Cpu patched_ref = run_steps();
  check_cpu_same(&patched_jit, &patched_ref,
                 "dirty low-RAM helper matches steps");
  check(patched_jit.gpr[16] == 100u,
        "dirty low-RAM lookup sees patched word");

  // A mapping change is a re-protection point: invalidated code compiles
  // again with protected low-RAM views.
  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  CachedBlock* reprotected =
      code_cache_lookup(cache, bus, helper_pc, nullptr, 0);
  check(reprotected != nullptr &&
            code_cache_compile_jit(cache, bus, reprotected),
        "low-RAM helper recompiles after map change");
  check(bus->low_ram_protected && !bus->low_ram_dirty &&
            reprotected->jit_chain_entry != nullptr,
        "map change re-enables low-RAM protection");

  // A JIT fastmem store into protected low RAM takes the same fault path and
  // is not mispatched as a checked-memory stub.
  u32 const writer_pc = 0x001A0000u;
  u32 const data_addr = 0x00003000u;
  pos = writer_pc;
  emit(encode_i(0x0D, 0, 10, data_addr));       // ori t2, zero, 0x3000
  emit(encode_i(0x09, 0, 11, 0x77));            // addiu t3, zero, 0x77
  emit(encode_i(0x2B, 10, 11, 0));              // sw t3, 0(t2)
  emit(encode_j(0x02, writer_pc));
  emit(0);
  CachedBlock* writer_block =
      code_cache_lookup(cache, bus, writer_pc, nullptr, 0);
  check(writer_block != nullptr &&
            code_cache_compile_jit(cache, bus, writer_block),
        "low-RAM writer block compiled");
  reset_cpu_for_program(machine, writer_pc);
  cache->jit->bind(cache->jit->ctx, bus);
  u32 const jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))
                              writer_block->jit_entry)(
      &machine->cpu, bus, cache, 0);
  cache->jit->unbind(cache->jit->ctx);
  Cpu const writer_cpu = machine->cpu;
  u32 const stored = bus_read32(bus, data_addr);
  check(!bus->low_ram_protected && bus->low_ram_dirty &&
            bus->low_ram_generation >= generation + 2 &&
            stored == 0x77u && writer_cpu.gpr[11] == 0x77u,
        "JIT fastmem low-RAM store completes after protecting fault");
  check(reprotected->jit_chain_entry == nullptr,
        "low-RAM write clears compiled chain entries");
  bus_write32(bus, data_addr, 0);
  reset_cpu_for_program(machine, writer_pc);
  u32 const ref_cycles =
      cpu_run_block(&machine->cpu, bus, writer_block);
  check_cpu_same(&writer_cpu, &machine->cpu,
                 "low-RAM writer matches interpreter");
  check(jit_cycles == ref_cycles, "low-RAM writer cycles match");
  check(bus_read32(bus, data_addr) == 0x77u, "writer reference store");

  arena_destroy(arena);
}

static void test_jit_compiled_block_list_flush() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "compiled-list JIT created");
  cpu_run_until(&machine->cpu, bus, cache, 0, {});

  u32 const pc_a = 0x001B0000u;
  u32 const pc_b = 0x001B0040u;
  for (u32 pc : {pc_a, pc_b}) {
    bus_write32(bus, pc + 0, encode_i(0x09, 8, 8, 1)); // addiu t0,t0,1
    bus_write32(bus, pc + 4, encode_j(0x02, pc));
    bus_write32(bus, pc + 8, 0);
  }
  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_a != nullptr && block_b != nullptr &&
            code_cache_compile_jit(cache, bus, block_a) &&
            code_cache_compile_jit(cache, bus, block_b),
        "compiled-list initial blocks compiled");
  check(cache->compiled_count == 2,
        "compiled list tracks initial compiled blocks");
  check(block_a->compiled_index != BLOCK_NO_INDEX &&
            block_b->compiled_index != BLOCK_NO_INDEX,
        "compiled blocks have list positions");
  void* const b_entry = block_b->jit_entry;

  bus_write32(bus, 0xFFFE0130u, 0); // guest FlushCache
  bus->immediate = false;
  cpu_run_until(&machine->cpu, bus, cache, 0, {});
  check(cache->compiled_count == 2 && block_a->jit_entry != nullptr &&
            block_b->jit_entry != nullptr,
        "FlushCache retains unchanged compiled blocks");

  bus_write32(bus, pc_a, encode_i(0x09, 8, 8, 2));
  bus->code_generation++;
  cpu_run_until(&machine->cpu, bus, cache, 0, {});
  check(cache->compiled_count == 1 && block_a->jit_entry == nullptr &&
            block_a->compiled_index == BLOCK_NO_INDEX &&
            block_b->jit_entry == b_entry &&
            block_b->compiled_index < cache->compiled_count,
        "compiled list removes only invalidated block");

  check(code_cache_lookup(cache, bus, pc_a, nullptr, 0) != nullptr &&
            code_cache_compile_jit(cache, bus, block_a),
        "invalidated block recompiles");
  check(cache->compiled_count == 2,
        "recompiled block rejoins compiled list");

  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  cpu_run_until(&machine->cpu, bus, cache, 0, {});
  check(cache->compiled_count == 0 && block_a->jit_entry == nullptr &&
            block_b->jit_entry == nullptr,
        "mapping change clears compiled list");

  arena_destroy(arena);
}

static void test_cpu_state_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  Cpu expected = machine->cpu;
  Cpu actual = machine->cpu;
  check(cpu_state_same(&expected, &actual),
        "identical CPU snapshots compare equal");

  actual.gpr[8] ^= 1;
  check(!cpu_state_same(&expected, &actual),
        "differential detects a register divergence");

  mem_copy(&actual, &expected, (iz)sizeof(Cpu));
  actual.cycles_total++;
  check(!cpu_state_same(&expected, &actual),
        "differential detects a cycle divergence");

  mem_copy(&actual, &expected, (iz)sizeof(Cpu));
  actual.cop0[COP0_CAUSE] ^= 1;
  check(!cpu_state_same(&expected, &actual),
        "differential detects a COP0 divergence");

  arena_destroy(arena);
}

static void test_load_delay_modes() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 base = 0x00100200;
  bus_write32(bus, 0x00100080, 0x12345678);
  bus_write32(bus, base + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, base + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, base + 8, 0x240A0001); // addiu t2, zero, 1
  write_jump(machine, base + 12, base);
  bus_write32(bus, base + 16, 0); // nop

  CachedBlock* block = code_cache_lookup(cache, bus, base, nullptr, 0);
  check(block != nullptr && block->ops[1].load_mode == BLOCK_LOAD_IMMEDIATE,
        "load commits immediately when the successor ignores it");

  reset_cpu_for_program(machine, base);
  u32 cycles = cpu_run_block(&machine->cpu, bus, block);
  Cpu block_cpu = machine->cpu;
  reset_cpu_for_program(machine, base);
  while (machine->cpu.cycles_total < cycles) {
    cpu_step(&machine->cpu, bus);
  }
  check_cpu_same(&block_cpu, &machine->cpu,
                 "immediate load matches single-step");

  base += 0x40;
  bus_write32(bus, base + 0, 0x3C090010); // lui t1
  bus_write32(bus, base + 4, 0x8D280080); // lw t0
  bus_write32(bus, base + 8, 0x24080007); // addiu t0, zero, 7
  write_jump(machine, base + 12, base);
  bus_write32(bus, base + 16, 0);

  block = code_cache_lookup(cache, bus, base, nullptr, 0);
  check(block != nullptr && block->ops[1].load_mode == BLOCK_LOAD_CANCEL,
        "load is cancelled by a write to its destination");
  reset_cpu_for_program(machine, base);
  cycles = cpu_run_block(&machine->cpu, bus, block);
  mem_copy(&block_cpu, &machine->cpu, (iz)sizeof(Cpu));
  check(machine->cpu.gpr[8] == 7, "cancelled load leaves the later write");
  reset_cpu_for_program(machine, base);
  while (machine->cpu.cycles_total < cycles) {
    cpu_step(&machine->cpu, bus);
  }
  check_cpu_same(&block_cpu, &machine->cpu,
                 "cancelled load matches single-step");

  base += 0x40;
  bus_write32(bus, base + 0, 0x3C090010); // lui t1
  bus_write32(bus, base + 4, 0x8D280080); // lw t0
  bus_write32(bus, base + 8, 0x01085021); // addu t2, t0, t0
  write_jump(machine, base + 12, base);
  bus_write32(bus, base + 16, 0);

  block = code_cache_lookup(cache, bus, base, nullptr, 0);
  check(block != nullptr && block->ops[1].load_mode == BLOCK_LOAD_DELAYED,
        "load stays delayed when the successor reads it");

  base += 0x40;
  bus_write32(bus, base + 0, 0x3C090010); // lui t1
  bus_write32(bus, base + 4, 0x8D280080); // lw t0
  bus_write32(bus, base + 8, 0x89280003); // lwl t0, 3(t1)
  write_jump(machine, base + 12, base);
  bus_write32(bus, base + 16, 0);

  block = code_cache_lookup(cache, bus, base, nullptr, 0);
  check(block != nullptr && block->ops[1].load_mode == BLOCK_LOAD_DELAYED,
        "load stays delayed before an lwl merge base");
  check(block->ops[2].load_mode == BLOCK_LOAD_IMMEDIATE,
        "lwl commits immediately when the jump ignores it");

  reset_cpu_for_program(machine, base);
  cycles = cpu_run_block(&machine->cpu, bus, block);
  mem_copy(&block_cpu, &machine->cpu, (iz)sizeof(Cpu));
  reset_cpu_for_program(machine, base);
  while (machine->cpu.cycles_total < cycles) {
    cpu_step(&machine->cpu, bus);
  }
  check_cpu_same(&block_cpu, &machine->cpu,
                 "lwl merge-base block matches single-step");

  arena_destroy(arena);
}

static void test_block_entry_interrupt_epc() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  u32 pc = 0x00100300;

  bus_write32(bus, pc + 0, 0x24080001);  // addiu t0, zero, 1
  bus_write32(bus, pc + 4, 0x24090002);  // addiu t1, zero, 2
  bus_write32(bus, pc + 8, 0x10000001);  // beq zero, zero, +1
  bus_write32(bus, pc + 12, 0);          // delay slot
  bus_write32(bus, pc + 16, 0x240A0003); // addiu t2, zero, 3
  write_jump(machine, pc + 20, pc);
  bus_write32(bus, pc + 24, 0);

  reset_cpu_for_program(machine, pc);
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 4, "interrupt epc first block");
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.pc == pc + 16, "interrupt epc reached the second block");

  // The block-entry interrupt must report the *next* instruction as EPC,
  // not the last instruction of the previous block.
  machine->cpu.current_pc = pc + 12;
  machine->cpu.cop0[COP0_SR] = SR_IEC | CAUSE_IP2;
  machine->cpu.cop0[COP0_CAUSE] = CAUSE_IP2;
  CpuWatch watch{nullptr, 0, nullptr};
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total + 10,
                watch);

  check(machine->cpu.cop0[COP0_EPC] == pc + 16, "block-entry interrupt EPC");

  arena_destroy(arena);
}

static void test_block_flush() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  u32 pc = 0x00100000;

  bus_write32(bus, pc + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc + 4, pc);
  bus_write32(bus, pc + 8, 0); // nop

  CachedBlock* block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 3, "flush test block built");

  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 1, "flush test initial value");

  bus_write32(bus, pc + 0, 0x24080002); // new instruction, no flush
  bus->immediate = false;
  block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 1, "cached block runs without a flush");

  bus_write32(bus, 0xFFFE0130u, 0); // FlushCache
  bus->immediate = false;
  block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 2, "flush rebuilds the block");

  arena_destroy(arena);
}

static u32 mult_then_read(Machine* machine, u32 rs, u32 mult_instruction,
                          u32 read_instruction) {
  Cpu* cpu = &machine->cpu;
  cpu->cycles_total = 0;
  cpu->muldiv_ready = 0;
  cpu->gpr[4] = rs;
  cpu->gpr[5] = 3;
  run_one_instruction(machine, 0x00100200, mult_instruction);
  return run_one_instruction(machine, 0x00100204, read_instruction);
}

static void test_dma_write_invalidates_code_cache() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  Machine* machine = machine_create(arena, MachineConfig{.disc = &disc});
  Bus* bus = &machine->bus;
  u32 const pc = 0x00100000;

  bus_write32(bus, pc + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc + 4, pc);
  bus_write32(bus, pc + 8, 0); // delay-slot nop
  CachedBlock* block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 3, "dma invalidation block built");

  // Prepare a four-byte CD-ROM DMA source containing addiu t0, zero, 2.
  u8 const replacement[4] = {0x02, 0x00, 0x08, 0x24};
  mem_copy(machine->cdrom.data, replacement, (iz)sizeof(replacement));
  machine->cdrom.data_len = (u16)sizeof(replacement);
  machine->cdrom.data_pending = true;
  machine->cdrom.data_pos = 0;
  machine->cdrom.data_request = false;

  bus_write8(bus, 0x1F801800, 0);
  bus_write8(bus, 0x1F801803, 0x80); // BFRD
  bus_write32(bus, 0x1F8010F0, DMA_DPCR_RESET | 0x00008000u);
  bus_write32(bus, 0x1F8010F4, 0x00880000u);
  bus_write32(bus, 0x1F8010B0, pc);          // D3_MADR
  bus_write32(bus, 0x1F8010B4, 1u);          // D3_BCR, one manual word
  bus_write32(bus, 0x1F8010B8, 0x11000000u); // start, device to RAM
  dma_run_pending(machine);
  check(bus_read32(bus, pc) == 0x24080002u,
        "dma invalidation replacement reached RAM");

  u32 const generation = bus->code_generation;
  bus_write32(bus, 0x1F8010B0, pc + 0x1000u);
  bus_write32(bus, 0x1F8010B4, 1u);
  bus_write32(bus, 0x1F8010B8, 0x11000000u);
  dma_run_pending(machine);
  check(bus->code_generation == generation,
        "unrelated dma keeps cached code generation");

  block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  check(block != nullptr, "dma invalidation block rebuilt");
  reset_cpu_for_program(machine, pc);
  bus->immediate = false;
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 2u,
        "dma-written instruction replaces stale cached code");

  arena_destroy(arena);
}

static void test_muldiv_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Cpu* cpu = &machine->cpu;

  check(mult_then_read(machine, 1, 0x00850018, 0x00001012) == 7,
        "fast mult stall");
  check(mult_then_read(machine, 0x1000, 0x00850018, 0x00001012) == 10,
        "medium mult stall");
  check(mult_then_read(machine, 0x100000, 0x00850018, 0x00001012) == 14,
        "slow mult stall");
  check(mult_then_read(machine, 0x100000, 0x00850019, 0x00001012) == 14,
        "slow multu stall");
  check(mult_then_read(machine, 1, 0x0085001A, 0x00001010) == 37, "div stall");
  check(mult_then_read(machine, 1, 0x0085001B, 0x00001010) == 37, "divu stall");

  cpu->cycles_total = 0;
  cpu->muldiv_ready = 0;
  cpu->gpr[4] = 0x100000;
  cpu->gpr[5] = 3;
  run_one_instruction(machine, 0x00100200, 0x00850018);
  cpu->gpr[4] = 1;
  run_one_instruction(machine, 0x00100200, 0x00850018);
  check(run_one_instruction(machine, 0x00100204, 0x00001012) == 7,
        "new multiply replaces the pending one");

  cpu->cycles_total = 0;
  cpu->muldiv_ready = 0;
  cpu->gpr[4] = 0x100000;
  run_one_instruction(machine, 0x00100200, 0x00850018);
  run_one_instruction(machine, 0x00100200, 0x00800011); // mthi $4
  check(run_one_instruction(machine, 0x00100204, 0x00001012) == 1,
        "mthi aborts the pending multiply");

  arena_destroy(arena);
}

static void test_gte_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Cpu* cpu = &machine->cpu;

  cpu->cop0[COP0_SR] = SR_CU2;
  check(run_one_instruction(machine, 0x00100300, 0x4A000001) == 16,
        "rtps cycles");
  check(run_one_instruction(machine, 0x00100300, 0x4A000006) == 9,
        "nclip cycles");
  check(run_one_instruction(machine, 0x00100300, 0x4A000016) == 45,
        "ncdt cycles");
  cpu->cop0[COP0_SR] = 0;

  arena_destroy(arena);
}

static void test_load_completes_on_interrupt() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Cpu* cpu = &machine->cpu;

  bus_write32(&machine->bus, 0x00100010, 0xDEADBEEFu);
  bus_write32(&machine->bus, 0x00100000, 0x8C820000u); // lw v0, 0(a0)

  cpu->gpr[2] = 0x11111111u;
  cpu->gpr[4] = 0x00100010u;
  check(run_one_instruction(machine, 0x00100000, 0x8C820000u) == 7,
        "load cycles");
  check(cpu->gpr[2] == 0x11111111u, "load waits for its delay slot");

  // A pending interrupt between the load and its delay slot completes the load
  // while the handler runs. ps1_docs/cpu/cpuspecifications.md (Load Delay)
  cpu->cop0[COP0_SR] = SR_IEC | CAUSE_IP2;
  cpu->cop0[COP0_CAUSE] = CAUSE_IP2;
  cpu->pc = 0x00100004;
  cpu->next_pc = 0x00100008;
  cpu->current_pc = 0x00100004;
  cpu->in_delay_slot = false;
  cpu->delay_next = false;
  bus_write32(&machine->bus, 0x00100004, 0);
  cpu_step(cpu, &machine->bus);

  check(cpu->exception_taken, "interrupt taken before the delay slot");
  check(cpu->gpr[2] == 0xDEADBEEFu,
        "pending load completes before the handler");

  cpu->cop0[COP0_SR] = 0;
  cpu->cop0[COP0_CAUSE] = 0;
  arena_destroy(arena);
}

static void test_disc_msf() {
  check(disc_to_bcd(59) == 0x59, "bcd encode");
  check(disc_from_bcd(0x59) == 59, "bcd decode");
  check(disc_bcd_valid(0x59) && !disc_bcd_valid(0x5A) && !disc_bcd_valid(0xA9),
        "bcd validity");

  DiscMsf msf = disc_lba_to_msf(0);
  check(msf.minute == 0x00 && msf.second == 0x02 && msf.frame == 0x00,
        "lba 0 is 00:02:00");
  msf = disc_lba_to_msf(150);
  check(msf.minute == 0x00 && msf.second == 0x04 && msf.frame == 0x00,
        "lba 150 is 00:04:00");

  u32 lba = 123;
  check(disc_msf_to_lba({0x00, 0x02, 0x00}, &lba) && lba == 0,
        "00:02:00 is lba 0");
  check(disc_msf_to_lba({0x00, 0x04, 0x00}, &lba) && lba == 150,
        "00:04:00 is lba 150");
  check(!disc_msf_to_lba({0x00, 0x02, 0x0F}, &lba), "non-bcd frame rejected");
  check(!disc_msf_to_lba({0x00, 0x00, 0x00}, &lba), "before lead-in rejected");
}

static bool make_sized_file(char const* path, u32 size) {
  std::FILE* file = std::fopen(path, "wb");
  if (!file) {
    return false;
  }
  if (size > 0) {
    if (std::fseek(file, (long)size - 1, SEEK_SET) != 0 ||
        std::fputc(0, file) == EOF) {
      std::fclose(file);
      return false;
    }
  }
  std::fclose(file);
  return true;
}

static void test_disc_cue() {
  char const* one_path = "slopstation_cue_one.bin";
  char const* a_path = "slopstation_cue_a.bin";
  char const* b_path = "slopstation_cue_b.bin";
  char const* cue_path = "slopstation_cue_test.cue";
  char const* iso_path = "slopstation_cue_test.iso";
  check(make_sized_file(one_path, 80 * DISC_SECTOR_SIZE), "cue file one");
  check(make_sized_file(a_path, 50 * DISC_SECTOR_SIZE), "cue file a");
  check(make_sized_file(b_path, 200 * DISC_SECTOR_SIZE), "cue file b");
  check(make_sized_file(iso_path, 16 * DISC_USER_DATA_SIZE), "iso file");

  // Fourteen tracks in one file: track 1 data, the rest audio.
  char cue_text[4096];
  iz pos = std::snprintf(cue_text, sizeof(cue_text),
                         "TITLE \"Test Disc\"\nFILE \"%s\" BINARY\n", one_path);
  for (u32 i = 0; i < 14; i++) {
    pos += std::snprintf(cue_text + pos, sizeof(cue_text) - pos,
                         "  TRACK %02u %s\n    INDEX 01 00:00:%02u\n", i + 1,
                         i == 0 ? "MODE2/2352" : "AUDIO", i * 5);
  }

  std::FILE* cue_file = std::fopen(cue_path, "wb");
  check(cue_file != nullptr, "cue file create");
  check(std::fwrite(cue_text, 1, (uz)pos, cue_file) == (uz)pos,
        "cue file write");
  std::fclose(cue_file);

  Disc disc{};
  DiscSector sector_scratch{};
  Str error;
  check(disc_load(&disc, str_from_cstr(cue_path), DiscRegion::America, &error),
        "cue loads through the file path");
  check(disc.present && disc.track_count == 14, "cue track count");
  check(disc.tracks[0].mode == DiscTrackMode::Mode2, "track 1 is data");
  check(disc.tracks[1].mode == DiscTrackMode::Audio, "track 2 is audio");
  check(disc.tracks[13].start_lba == 65, "last track start");
  check(disc.lead_out_lba == 80, "lead-out at the end of the file");
  check(disc_title(&disc) == "Test Disc", "cue title");
  disc_unload(&disc);

  // Two files: the second track starts after the first file plus its pregap.
  char multi[512];
  pos = std::snprintf(multi, sizeof(multi),
                      "FILE \"%s\" BINARY\n"
                      "  TRACK 01 MODE2/2352\n"
                      "    INDEX 01 00:00:00\n"
                      "FILE \"%s\" BINARY\n"
                      "  TRACK 02 AUDIO\n"
                      "    INDEX 00 00:00:00\n"
                      "    INDEX 01 00:02:00\n",
                      a_path, b_path);
  check(disc_parse_cue(&disc, str_from_cstr(multi), Str{}, DiscRegion::America,
                       &error),
        "two-file cue parses");
  check(disc.track_count == 2, "two-file track count");
  check(disc.tracks[1].start_lba == 200,
        "second file starts after the first plus pregap");
  check(disc.tracks[1].file_offset == 150 * DISC_SECTOR_SIZE,
        "pregap offset in the second file");
  check(disc.lead_out_lba == 250, "two-file lead-out");
  disc_unload(&disc);

  // One file per track, the layout of common PAL per-track rips: each audio
  // file starts with a two-second INDEX 00 pregap.
  char const* per_track_path = "slopstation_cue_per_track.cue";
  char per_track[4096];
  iz per_track_pos =
      std::snprintf(per_track, sizeof(per_track), "TITLE \"Per Track\"\n");
  for (u32 i = 0; i < 14; i++) {
    char name[64];
    std::snprintf(name, sizeof(name), "slopstation_cue_track_%02u.bin", i + 1);
    u32 sectors = i == 0 ? 80 : 200 + i;
    check(make_sized_file(name, sectors * DISC_SECTOR_SIZE), "per-track file");
    if (i == 0) {
      per_track_pos += std::snprintf(
          per_track + per_track_pos, sizeof(per_track) - (uz)per_track_pos,
          "FILE \"%s\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n",
          name);
    } else {
      per_track_pos += std::snprintf(
          per_track + per_track_pos, sizeof(per_track) - (uz)per_track_pos,
          "FILE \"%s\" BINARY\n  TRACK %02u AUDIO\n"
          "    INDEX 00 00:00:00\n    INDEX 01 00:02:00\n",
          name, i + 1);
    }
  }

  std::FILE* per_track_file = std::fopen(per_track_path, "wb");
  check(per_track_file != nullptr, "per-track cue create");
  check(std::fwrite(per_track, 1, (uz)per_track_pos, per_track_file) ==
            (uz)per_track_pos,
        "per-track cue write");
  std::fclose(per_track_file);

  check(disc_parse_cue(&disc, str_from_cstr(per_track), Str{},
                       DiscRegion::America, &error),
        "one-file-per-track cue parses");
  check(disc.track_count == 14 && disc.file_count == 14,
        "per-track file and track counts");
  check(disc.tracks[0].end_lba == 80, "data track ends at its own file");
  check(disc.tracks[1].start_lba == 230,
        "second track starts after its own pregap");
  check(disc.tracks[1].end_lba == 281, "audio track ends at its own file");
  check(disc.lead_out_lba == 2771, "per-track lead-out");

  bool tails_ok = true;
  for (iz i = 0; i < disc.track_count; i++) {
    DiscSector tail{};
    if (!disc_read_sector(&disc, disc.tracks[i].end_lba - 1, &tail)) {
      tails_ok = false;
    }
  }
  check(tails_ok, "every track tail reads from its own file");
  check(!disc_read_sector(&disc, disc.lead_out_lba, &sector_scratch),
        "sectors at the lead-out have no file");
  check(disc_read_sector(&disc, disc.tracks[1].index0_lba, &sector_scratch),
        "a per-track pregap reads from the next track file");
  DiscPosition pregap_position{};
  check(disc_position(&disc, disc.tracks[1].index0_lba, &pregap_position) &&
            pregap_position.index == 0,
        "pregap position reports index 0");
  disc_unload(&disc);

  // A declared PREGAP carries no bytes, so it is not part of the track before
  // it and the preceding track ends at its own last sector.
  Str pregap = "FILE \"slopstation_cue_a.bin\" BINARY\n"
               "  TRACK 01 MODE2/2352\n"
               "    INDEX 01 00:00:00\n"
               "PREGAP 00:02:00\n"
               "FILE \"slopstation_cue_b.bin\" BINARY\n"
               "  TRACK 02 AUDIO\n"
               "    INDEX 01 00:00:00\n";
  check(disc_parse_cue(&disc, pregap, Str{}, DiscRegion::America, &error),
        "pregap cue parses");
  check(disc.tracks[0].end_lba == 50,
        "track before a pregap ends at its own file");
  check(disc.tracks[1].start_lba == 200, "pregap shifts the next file base");
  check(disc.lead_out_lba == 400, "pregap lead-out");
  check(disc_read_sector(&disc, 49, &sector_scratch),
        "sector before a pregap reads");
  check(!disc_read_sector(&disc, 50, &sector_scratch),
        "pregap sectors have no track");
  disc_unload(&disc);

  // A 2336-byte Mode 2 dump omits the sync bytes; the loader restores them.
  char const* c2336_path = "slopstation_cue_2336.bin";
  std::FILE* c2336 = std::fopen(c2336_path, "wb");
  check(c2336 != nullptr, "2336 fixture create");
  u8 c2336_sector[2336] = {};
  c2336_sector[3] = 2;
  for (u32 i = 0; i < 10; i++) {
    check(std::fwrite(c2336_sector, 1, sizeof(c2336_sector), c2336) ==
              sizeof(c2336_sector),
          "2336 fixture write");
  }
  std::fclose(c2336);
  Str c2336_cue =
      "FILE \"slopstation_cue_2336.bin\" BINARY\n  TRACK 01 MODE2/2336\n   "
      " INDEX 01 00:00:00\n";
  check(disc_parse_cue(&disc, c2336_cue, Str{}, DiscRegion::America, &error),
        "2336 cue parses");
  DiscSector c2336_read{};
  check(disc_read_sector(&disc, 0, &c2336_read), "2336 sector reads");
  check(c2336_read.mode == 2 && c2336_read.data_offset == 24,
        "2336 sector is restored to 2352");
  disc_unload(&disc);
  std::remove(c2336_path);

  // Unsupported track modes are rejected.
  Str bad = "FILE \"slopstation_cue_one.bin\" BINARY\n  TRACK 01 MODE1/1024\n  "
            "  INDEX "
            "01 00:00:00\n";
  check(!disc_parse_cue(&disc, bad, Str{}, DiscRegion::America, &error),
        "bad mode rejected");
  check(error.len > 0, "bad mode sets a diagnostic");
  disc_unload(&disc);

  // A plain ISO is one Mode 1 user-data track.
  check(disc_load(&disc, str_from_cstr(iso_path), DiscRegion::America, &error),
        "iso loads");
  check(disc.track_count == 1 && disc.lead_out_lba == 16,
        "iso track and lead-out");
  check(disc.files[0].sector_size == DISC_USER_DATA_SIZE, "iso sector size");
  check(disc.tracks[0].mode == DiscTrackMode::Mode1, "iso is mode 1");
  disc_unload(&disc);

  std::remove(one_path);
  std::remove(a_path);
  std::remove(b_path);
  std::remove(cue_path);
  std::remove(iso_path);
  std::remove(per_track_path);
  for (u32 i = 0; i < 14; i++) {
    char name[64];
    std::snprintf(name, sizeof(name), "slopstation_cue_track_%02u.bin", i + 1);
    std::remove(name);
  }
}

static void test_disc_title_serial() {
  char const* path = "Crash Bandicoot (USA).iso";
  std::FILE* file = std::fopen(path, "wb");
  check(file != nullptr, "title image create");
  u8 sector[DISC_USER_DATA_SIZE];
  bool ok = true;
  for (u32 lba = 0; lba < 17 && ok; lba++) {
    mem_zero(sector, (iz)sizeof(sector));
    if (lba == 16) {
      sector[0] = 1;
      mem_copy(sector + 1, "CD001", 5);
      sector[6] = 1;
      mem_set(sector + 40, ' ', 32);
      mem_copy(sector + 40, "SCUS-94900", 10);
    }
    ok = std::fwrite(sector, 1, sizeof(sector), file) == sizeof(sector);
  }
  std::fclose(file);
  check(ok, "title image write");

  Disc disc{};
  Str error;
  check(disc_load(&disc, str_from_cstr(path), DiscRegion::America, &error),
        "title image loads");
  check(disc_title(&disc) == "Crash Bandicoot (USA)",
        "path title beats serial");
  disc_unload(&disc);
  std::remove(path);
}

static void mdec_load_tables(Machine* machine) {
  u32 quant[32];
  for (u32 i = 0; i < 32; i++) {
    quant[i] = 0x10101010u;
  }
  bus_write32(&machine->bus, MDEC_BASE, (2u << 29) | 1u);
  for (u32 i = 0; i < 32; i++) {
    bus_write32(&machine->bus, MDEC_BASE, quant[i]);
  }

  u32 scale[32];
  for (u32 i = 0; i < 32; i++) {
    scale[i] = (u32)MDEC_STANDARD_SCALE[i * 2] |
               ((u32)MDEC_STANDARD_SCALE[i * 2 + 1] << 16);
  }
  bus_write32(&machine->bus, MDEC_BASE, 3u << 29);
  for (u32 i = 0; i < 32; i++) {
    bus_write32(&machine->bus, MDEC_BASE, scale[i]);
  }
}

static void mdec_test_drain(Machine* machine);

static void test_mdec_registers() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(bus_read32(&machine->bus, MDEC_BASE + 4) == 0x80040000u,
        "mdec reset status");

  bus_write32(&machine->bus, MDEC_BASE, (1u << 29) | (2u << 27) | 6u);
  u32 status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check(((status >> 25) & 3u) == 2u, "mdec depth reflected");
  check((status & 0xFFFFu) == 5u, "mdec remaining words");
  check((status & (1u << 29)) != 0, "mdec busy");

  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, 0);
  }
  // The decode drains over guest cycles after the last parameter word.
  check((bus_read32(&machine->bus, MDEC_BASE + 4) & (1u << 29)) != 0,
        "mdec busy while draining");
  mdec_test_drain(machine);
  status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check((status & (1u << 29)) == 0, "mdec not busy after the drain");

  arena_destroy(arena);
}

static void test_mdec_flat_macroblock() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  u32 stream[6] = {
      0xFE000000u, 0xFE000000u, 0xFE0001FFu,
      0xFE0001FFu, 0xFE0001FFu, 0xFE0001FFu,
  };
  bus_write32(&machine->bus, MDEC_BASE, (1u << 29) | (2u << 27) | 6u);
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, stream[i]);
  }
  mdec_test_drain(machine);

  u32 status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check((status & (1u << 31)) == 0, "mdec output available");

  u32 words[192];
  for (u32 i = 0; i < 192; i++) {
    words[i] = bus_read32(&machine->bus, MDEC_BASE);
  }
  u32 nonwhite = 0;
  for (u32 i = 0; i < 192; i++) {
    if (words[i] != 0xFFFFFFFFu) {
      nonwhite++;
    }
  }
  check(nonwhite == 0, "mdec flat 24bpp white");
  check((bus_read32(&machine->bus, MDEC_BASE + 4) & (1u << 31)) != 0,
        "mdec output empty after read");

  // 15bpp, unsigned, bit 15 set: each 16-bit pixel is FFFFh.
  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (3u << 27) | (1u << 25) | 6u);
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, stream[i]);
  }
  mdec_test_drain(machine);
  bool white15 = true;
  u32 first15 = bus_read32(&machine->bus, MDEC_BASE);
  if (first15 != 0xFFFFFFFFu) {
    white15 = false;
  }
  for (u32 i = 1; i < 128; i++) {
    if (bus_read32(&machine->bus, MDEC_BASE) != 0xFFFFFFFFu) {
      white15 = false;
    }
  }
  check(white15, "mdec flat 15bpp white");

  // Chromatic flat macroblock: Cr DC only (256), Cb and Y zero. The result
  // is reddish (R high, B mid, G low), which pins the channel order: a
  // BGR packing would put the largest byte first instead of last.
  u32 const chroma_stream[6] = {
      0xFE000100u, 0xFE000000u, 0xFE000000u,
      0xFE000000u, 0xFE000000u, 0xFE000000u,
  };
  bus_write32(&machine->bus, MDEC_BASE, (1u << 29) | (2u << 27) | 6u);
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, chroma_stream[i]);
  }
  mdec_test_drain(machine);
  u32 const word24 = bus_read32(&machine->bus, MDEC_BASE);
  u32 const byte0 = word24 & 0xFFu;
  u32 const byte1 = (word24 >> 8) & 0xFFu;
  u32 const byte2 = (word24 >> 16) & 0xFFu;
  check(byte0 > byte2 && byte2 > byte1, "mdec 24bpp output order is RGB");

  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (3u << 27) | (1u << 25) | 6u);
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, MDEC_BASE, chroma_stream[i]);
  }
  mdec_test_drain(machine);
  u32 const pixel15 = bus_read32(&machine->bus, MDEC_BASE) & 0xFFFFu;
  check((pixel15 & 0x1Fu) > ((pixel15 >> 10) & 0x1Fu) &&
            (pixel15 & 0x8000u) != 0,
        "mdec 15bpp output order is RGB");

  arena_destroy(arena);
}

// Colored-macroblock stream builder for MDEC output tests. A block starts with
// a DC coefficient and carries optional (zigzag index, AC value) pairs.
struct MdecTestStream {
  u16 halfwords[1024];
  u32 count;
};

static void mdec_test_block(MdecTestStream* s, s32 dc, u32 const* indices,
                            s32 const* values, u32 count) {
  s->halfwords[s->count++] = (u16)((1u << 10) | ((u32)dc & 0x3FFu));
  u32 last = 0;
  for (u32 i = 0; i < count; i++) {
    u32 run = indices[i] - last - 1u;
    s->halfwords[s->count++] = (u16)((run << 10) | ((u32)values[i] & 0x3FFu));
    last = indices[i];
  }
  s->halfwords[s->count++] = 0xFE00u;
}

static void mdec_test_drain(Machine* machine) {
  for (u32 i = 0; i < 4096 && machine->mdec.decoding; i++) {
    mdec_step(&machine->mdec, MDEC_MB_CYCLES);
  }
}

static void mdec_test_run(Machine* machine, MdecTestStream const* s,
                          u32 depth) {
  u32 words = (s->count + 1u) / 2u;
  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (depth << 27) | (1u << 25) | words);
  for (u32 i = 0; i < words; i++) {
    u32 lo = s->halfwords[i * 2u];
    u32 hi = (i * 2u + 1u < s->count) ? s->halfwords[i * 2u + 1u] : 0xFE00u;
    bus_write32(&machine->bus, MDEC_BASE, lo | (hi << 16));
  }
  mdec_test_drain(machine);
}

static void mdec_test_read(Machine* machine, u32 words, u8* out) {
  for (u32 i = 0; i < words; i++) {
    u32 value = bus_read32(&machine->bus, MDEC_BASE);
    out[i * 4u + 0] = (u8)(value & 0xFFu);
    out[i * 4u + 1] = (u8)((value >> 8) & 0xFFu);
    out[i * 4u + 2] = (u8)((value >> 16) & 0xFFu);
    out[i * 4u + 3] = (u8)((value >> 24) & 0xFFu);
  }
}

static u32 mdec_test_hash(u8 const* data, u32 bytes) {
  u32 hash = 2166136261u;
  for (u32 i = 0; i < bytes; i++) {
    hash = (hash ^ data[i]) * 16777619u;
  }
  return hash;
}

static void test_mdec_golden_output() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  // Two macroblocks: a flat one and one with AC content in the luma blocks.
  // Chroma stays DC-only so a transform difference shows up as a matching
  // RGB difference, which lets the fast path be compared within one LSB.
  MdecTestStream stream{};
  mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  for (u32 i = 0; i < 4; i++) {
    mdec_test_block(&stream, 64, nullptr, nullptr, 0);
  }
  u32 const y1_indices[1] = {5};
  s32 const y1_values[1] = {48};
  u32 const y2_indices[2] = {3, 12};
  s32 const y2_values[2] = {24, -20};
  u32 const y3_indices[1] = {9};
  s32 const y3_values[1] = {-40};
  u32 const y4_indices[2] = {7, 20};
  s32 const y4_values[2] = {12, 8};
  mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  mdec_test_block(&stream, 32, y1_indices, y1_values, 1);
  mdec_test_block(&stream, -32, y2_indices, y2_values, 2);
  mdec_test_block(&stream, 16, y3_indices, y3_values, 1);
  mdec_test_block(&stream, 8, y4_indices, y4_values, 2);

  u8 direct24[2 * 192 * 4];
  u8 direct15[2 * 128 * 4];
  u8 fast24[2 * 192 * 4];

  // Direct matrix transform: the golden output pins the refactor.
  machine->mdec.scale_standard = false;
  mdec_test_run(machine, &stream, 2);
  mdec_test_read(machine, 2 * 192, direct24);
  check(mdec_test_hash(direct24, sizeof(direct24)) == 0x76F61D2Bu,
        "mdec 24bpp golden output");
  mdec_test_run(machine, &stream, 3);
  mdec_test_read(machine, 2 * 128, direct15);
  check(mdec_test_hash(direct15, sizeof(direct15)) == 0xF8909459u,
        "mdec 15bpp golden output");

  // Fast transform must agree within two LSB per channel.
  machine->mdec.scale_standard = true;
  mdec_test_run(machine, &stream, 2);
  mdec_test_read(machine, 2 * 192, fast24);
  u32 constexpr channel_byte[4] = {1, 1, 1, 0}; // 24bpp is R,G,B per pixel
  u32 worst = 0;
  for (u32 i = 0; i < sizeof(direct24); i++) {
    if (channel_byte[i % 4] == 0) {
      continue;
    }
    u32 const diff = (u32)std::abs((int)fast24[i] - (int)direct24[i]);
    if (diff > worst) {
      worst = diff;
    }
  }
  check(worst <= 2, "mdec fast idct within two LSB of the direct transform");

  arena_destroy(arena);
}

static void test_mdec_incremental_decode() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  // Two flat macroblocks: distinct luma makes partial output observable.
  MdecTestStream stream{};
  for (u32 mb = 0; mb < 2; mb++) {
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
    for (u32 y = 0; y < 4; y++) {
      mdec_test_block(&stream, mb == 0 ? 0 : 16, nullptr, nullptr, 0);
    }
  }

  u32 words = (stream.count + 1u) / 2u;
  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (2u << 27) | (1u << 25) | words);
  for (u32 i = 0; i < words; i++) {
    u32 lo = stream.halfwords[i * 2u];
    u32 hi =
        (i * 2u + 1u < stream.count) ? stream.halfwords[i * 2u + 1u] : 0xFE00u;
    bus_write32(&machine->bus, MDEC_BASE, lo | (hi << 16));
  }

  // The stream is complete, but no macroblock has decoded yet.
  u32 status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check((status & (1u << 29)) != 0, "mdec busy after the last input word");
  check((status & (1u << 31)) != 0, "mdec output empty before decode cycles");
  check(machine->mdec.decoding, "mdec decode is draining");

  // One macroblock's worth of cycles produces the first macroblock only.
  mdec_step(&machine->mdec, MDEC_MB_CYCLES);
  status = bus_read32(&machine->bus, MDEC_BASE + 4);
  check((status & (1u << 31)) == 0, "mdec output available while still busy");
  check((status & (1u << 29)) != 0, "mdec still busy after one macroblock");
  u32 const first_pixel = bus_read32(&machine->bus, MDEC_BASE);
  check((first_pixel & 0xFFu) == 128u,
        "first macroblock pixel decodes immediately");

  // Draining the rest clears busy.
  mdec_test_drain(machine);
  check((bus_read32(&machine->bus, MDEC_BASE + 4) & (1u << 29)) == 0,
        "mdec not busy after the full drain");

  arena_destroy(arena);
}

static void test_mdec_dma_out_waits() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  // One flat macroblock whose first pixel is 128 (luma DC zero).
  MdecTestStream stream{};
  for (u32 block = 0; block < 6; block++) {
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  }
  u32 words = (stream.count + 1u) / 2u;
  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (2u << 27) | (1u << 25) | words);
  for (u32 i = 0; i < words; i++) {
    u32 lo = stream.halfwords[i * 2u];
    u32 hi =
        (i * 2u + 1u < stream.count) ? stream.halfwords[i * 2u + 1u] : 0xFE00u;
    bus_write32(&machine->bus, MDEC_BASE, lo | (hi << 16));
  }

  u32 const out_addr = 0x00100000;
  for (u32 i = 0; i < 192; i++) {
    bus_write32(&machine->bus, out_addr + i * 4u, 0xDEADBEEFu);
  }

  bus_write32(&machine->bus, DMA_BASE + DMA_DPCR_OFFSET, 0x7FFFFFFFu);
  u32 const chcr_addr =
      DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE + 8u;
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE, out_addr);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE + 4u,
              (1u << 16) | 192u);
  bus_write32(&machine->bus, chcr_addr, (1u << 24) | (1u << 9));

  // Nothing is decoded yet, so the transfer must wait rather than move zeros.
  dma_run_pending(machine);
  check(bus_read32(&machine->bus, out_addr) == 0xDEADBEEFu,
        "mdec dma out waits for decoded output");
  check((bus_read32(&machine->bus, chcr_addr) & (1u << 24)) != 0,
        "mdec dma out stays started while waiting");

  // Advance decode and the DMA retry until the transfer completes.
  for (u32 i = 0;
       i < 64 && (machine->mdec.decoding || machine->dma.mdec_wait_active);
       i++) {
    mdec_step(&machine->mdec, MDEC_MB_CYCLES);
    dma_tick(machine, MDEC_MB_CYCLES);
  }
  check((bus_read32(&machine->bus, chcr_addr) & (1u << 24)) == 0,
        "mdec dma out completes after decoding");
  check((bus_read32(&machine->bus, out_addr) & 0xFFu) == 128u,
        "mdec dma out transfers decoded pixels");

  arena_destroy(arena);
}

static void test_mdec_dma() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  mdec_load_tables(machine);

  u32 const stream_addr = 0x00100000;
  u32 const output_addr = 0x00101000;
  u32 stream[6] = {
      0xFE000000u, 0xFE000000u, 0xFE0001FFu,
      0xFE0001FFu, 0xFE0001FFu, 0xFE0001FFu,
  };
  for (u32 i = 0; i < 6; i++) {
    bus_write32(&machine->bus, stream_addr + i * 4, stream[i]);
    bus_write32(&machine->bus, output_addr + i * 4, 0);
  }

  // Enable every channel in DPCR.
  bus_write32(&machine->bus, DMA_BASE + DMA_DPCR_OFFSET, 0x7FFFFFFFu);

  bus_write32(&machine->bus, MDEC_BASE, (1u << 29) | (2u << 27) | 6u);

  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE, stream_addr);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE + 4,
              (1u << 16) | 6u);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE + 8,
              (1u << 24) | (1u << 9) | 1u);
  dma_run_pending(machine);
  mdec_test_drain(machine);

  check((bus_read32(&machine->bus, MDEC_BASE + 4) & (1u << 31)) == 0,
        "mdec dma in produced output");
  check((bus_read32(&machine->bus,
                    DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE) ==
         stream_addr + 6u * 4u),
        "mdec dma in advanced madr");
  check((bus_read32(&machine->bus,
                    DMA_BASE + DMA_CHANNEL_MDEC_IN * DMA_CHANNEL_STRIDE + 4) &
         0xFFFF0000u) == 0,
        "mdec dma in consumed the block count");

  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE,
              output_addr);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE + 4,
              (1u << 16) | 192u);
  bus_write32(&machine->bus,
              DMA_BASE + DMA_CHANNEL_MDEC_OUT * DMA_CHANNEL_STRIDE + 8,
              (1u << 24) | (1u << 9));
  dma_run_pending(machine);

  bool white = true;
  for (u32 i = 0; i < 192; i++) {
    if (bus_read32(&machine->bus, output_addr + i * 4) != 0xFFFFFFFFu) {
      white = false;
    }
  }
  check(white, "mdec dma out wrote the frame");
  check((bus_read32(&machine->bus, DMA_BASE + DMA_DPCR_OFFSET) & (1u << 3)) !=
            0,
        "mdec in channel enabled");

  arena_destroy(arena);
}

static void test_disc_sector() {
  u8 raw[DISC_SECTOR_SIZE];
  for (u32 i = 0; i < DISC_SECTOR_SIZE; i++) {
    raw[i] = (u8)i;
  }
  raw[15] = 2;
  raw[18] = 0x64; // audio + real-time submode, Form 2

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = raw;
  disc.files[0].map.size = DISC_SECTOR_SIZE;
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].start_lba = 0;
  disc.tracks[0].end_lba = 1;
  disc.lead_out_lba = 1;

  DiscSector sector{};
  check(disc_read_sector(&disc, 0, &sector), "raw mode 2 sector");
  check(sector.mode == 2 && sector.data_offset == 24, "mode 2 data offset");
  check(sector.raw[24] == 24, "mode 2 user data follows the header");
  check(sector.submode == 0x64 && sector.data_length == 2324, "form 2 submode");
  check(!disc_read_sector(&disc, 1, &sector),
        "sector past the track is rejected");

  raw[15] = 1;
  check(disc_read_sector(&disc, 0, &sector), "raw mode 1 sector");
  check(sector.mode == 1 && sector.data_offset == 16, "mode 1 data offset");

  u8 iso[DISC_USER_DATA_SIZE];
  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    iso[i] = (u8)(0xA0 + (i & 0x0F));
  }
  Disc iso_disc{};
  iso_disc.present = true;
  iso_disc.file_count = 1;
  iso_disc.files[0].map.data = iso;
  iso_disc.files[0].map.size = DISC_USER_DATA_SIZE;
  iso_disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  iso_disc.track_count = 1;
  iso_disc.tracks[0].number = 1;
  iso_disc.tracks[0].mode = DiscTrackMode::Mode2;
  iso_disc.tracks[0].end_lba = 1;
  iso_disc.lead_out_lba = 1;

  check(disc_read_sector(&iso_disc, 0, &sector), "iso sector");
  check(sector.raw[0] == 0x00 && sector.raw[1] == 0xFF &&
            sector.raw[11] == 0x00,
        "iso sync");
  check(sector.raw[12] == 0x00 && sector.raw[13] == 0x02 &&
            sector.raw[14] == 0x00 && sector.raw[15] == 2,
        "iso header from lba 0");
  check(sector.data_offset == 24 && sector.raw[24] == iso[0], "iso user data");
}

static void test_disc_position_region() {
  Arena* arena = arena_create(1 << 20);
  u32 const sector_count = 80;
  u8* data = push_array(arena, u8, sector_count * DISC_SECTOR_SIZE);

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = sector_count * DISC_SECTOR_SIZE;
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 3;

  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].index0_lba = 0;
  disc.tracks[0].start_lba = 0;
  disc.tracks[0].end_lba = 5;
  disc.tracks[0].file_offset = 0;

  disc.tracks[1].number = 2;
  disc.tracks[1].mode = DiscTrackMode::Audio;
  disc.tracks[1].index0_lba = 5;
  disc.tracks[1].start_lba = 5;
  disc.tracks[1].end_lba = 10;
  disc.tracks[1].file_offset = 5 * DISC_SECTOR_SIZE;

  disc.tracks[2].number = 3;
  disc.tracks[2].mode = DiscTrackMode::Audio;
  disc.tracks[2].index0_lba = 10;
  disc.tracks[2].start_lba = 10;
  disc.tracks[2].end_lba = 80;
  disc.tracks[2].file_offset = 10 * DISC_SECTOR_SIZE;
  disc.lead_out_lba = 80;

  DiscPosition position{};
  check(disc_position(&disc, 3, &position), "position in track 1");
  check(position.track == 0x01 && position.index == 0x01, "track and index");
  check(position.relative.minute == 0x00 && position.relative.second == 0x00 &&
            position.relative.frame == 0x03,
        "relative msf");
  check(position.absolute.minute == 0x00 && position.absolute.second == 0x02 &&
            position.absolute.frame == 0x03,
        "absolute msf");

  check(disc_position(&disc, 10, &position), "position in track 3");
  check(position.track == 0x03 && position.relative.frame == 0x00,
        "audio track position");
  check(position.absolute.second == 0x02 && position.absolute.frame == 0x10,
        "audio absolute msf");
  check(!disc_position(&disc, 80, &position),
        "position past the lead-out is rejected");

  // Sector 4 holds the license line at user-data offset 20h.
  u8* license = data + 4 * DISC_SECTOR_SIZE;
  license[15] = 2;
  mem_copy(license + 24 + 0x20, "Sony Computer Entertainment Amer  ica ", 32);
  check(disc_detect_region(&disc, DiscRegion::Europe) == DiscRegion::America,
        "american region");
  mem_copy(license + 24 + 0x20, "Sony Computer Entertainment Euro pe   ", 32);
  check(disc_detect_region(&disc, DiscRegion::America) == DiscRegion::Europe,
        "european region");
  mem_copy(license + 24 + 0x20, "Sony Computer Entertainment Inc.\n", 32);
  check(disc_detect_region(&disc, DiscRegion::America) == DiscRegion::Japan,
        "japanese region");
  mem_set(license + 24 + 0x20, 0, 32);
  check(disc_detect_region(&disc, DiscRegion::Europe) == DiscRegion::Europe,
        "missing license falls back");

  arena_destroy(arena);
}

static void test_region_from_exe() {
  u8 header[0x800] = {};
  Str data((char const*)header, (iz)sizeof(header));

  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::America,
        "zero-filled exe header falls back to America");
  check(region_from_exe(data, ConsoleRegion::Japan) == ConsoleRegion::Japan,
        "zero-filled exe header keeps the fallback");

  Str europe = "Sony Computer Entertainment Inc. for Europe area";
  mem_copy(header + 0x4C, europe.data, europe.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::Europe,
        "european exe marker");

  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  Str japan = "Sony Computer Entertainment Inc. for Japan area";
  mem_copy(header + 0x4C, japan.data, japan.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::Japan,
        "japanese exe marker");

  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  Str america = "Sony Computer Entertainment Inc. for North America area";
  mem_copy(header + 0x4C, america.data, america.len);
  check(region_from_exe(data, ConsoleRegion::Europe) == ConsoleRegion::America,
        "american exe marker");

  // The documented marker strings are exact and case-sensitive.
  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  Str lower = "sony computer entertainment inc. for europe area";
  mem_copy(header + 0x4C, lower.data, lower.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::America,
        "lowercase exe marker does not match");

  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  mem_copy(header + 0x100, europe.data, europe.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::America,
        "marker text outside the marker field does not match");

  mem_set(header + 0x4C, 0, (iz)sizeof(header) - 0x4C);
  mem_copy(header + 0x4D, europe.data, europe.len);
  check(region_from_exe(data, ConsoleRegion::America) == ConsoleRegion::America,
        "marker text not starting at offset 0x4C does not match");
}

static void test_region_from_bios() {
  Arena* arena = arena_create(8 << 20);
  constexpr iz BIOS_SIZE = 512 * 1024;
  u8* bios = push_array(arena, u8, BIOS_SIZE);
  mem_zero(bios, BIOS_SIZE);
  Str data((char const*)bios, BIOS_SIZE);

  check(region_from_bios(data, ConsoleRegion::America) ==
            ConsoleRegion::America,
        "bios without a version string falls back");
  check(region_from_bios(str_take_head(data, 0x7FF32), ConsoleRegion::Europe) ==
            ConsoleRegion::Europe,
        "short bios keeps the fallback");

  Str europe = "System ROM Version 3.0 01/06/97 E";
  mem_copy(bios + 0x7FF32, europe.data, europe.len);
  check(region_from_bios(data, ConsoleRegion::America) == ConsoleRegion::Europe,
        "european bios version");

  mem_set(bios + 0x7FF32, 0, 0x40);
  Str america = "System ROM Version 2.2 12/04/95 A";
  mem_copy(bios + 0x7FF32, america.data, america.len);
  check(region_from_bios(data, ConsoleRegion::Europe) == ConsoleRegion::America,
        "american bios version");

  mem_set(bios + 0x7FF32, 0, 0x40);
  Str japan = "System ROM Version 2.2 12/04/95 J";
  mem_copy(bios + 0x7FF32, japan.data, japan.len);
  check(region_from_bios(data, ConsoleRegion::America) == ConsoleRegion::Japan,
        "japanese bios version");

  mem_set(bios + 0x7FF32, 0, 0x40);
  Str no_letter = "System ROM Version 1.1 01/22/95";
  mem_copy(bios + 0x7FF32, no_letter.data, no_letter.len);
  check(region_from_bios(data, ConsoleRegion::Europe) == ConsoleRegion::Europe,
        "letter-less bios version keeps the fallback");

  mem_set(bios + 0x7FF32, 0, 0x40);
  Str masked = "System ROM Version 4.4 03/24/00 ..XXX..";
  mem_copy(bios + 0x7FF32, masked.data, masked.len);
  check(region_from_bios(data, ConsoleRegion::Japan) == ConsoleRegion::Japan,
        "masked bios version keeps the fallback");

  arena_destroy(arena);
}

static void test_cdrom_registers() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  bus_write8(&machine->bus, 0x1F801800, 1);
  check((bus_read8(&machine->bus, 0x1F801800) & 3) == 1, "cdrom bank switch");
  bus_write8(&machine->bus, 0x1F801800, 0);
  check((bus_read8(&machine->bus, 0x1F801800) & 3) == 0, "cdrom bank 0");

  u32 word = bus_read32(&machine->bus, 0x1F801800);
  u8 byte = (u8)word;
  check(byte == (u8)(word >> 8) && byte == (u8)(word >> 16) &&
            byte == (u8)(word >> 24),
        "cdrom hsts word replication");

  check((bus_read8(&machine->bus, 0x1F801800) & 0x08) != 0,
        "parameter empty initially");
  check((bus_read8(&machine->bus, 0x1F801800) & 0x10) != 0,
        "parameter ready initially");
  bus_write8(&machine->bus, 0x1F801802, 0x12);
  check((bus_read8(&machine->bus, 0x1F801800) & 0x08) == 0,
        "parameter not empty after a write");

  bus_write8(&machine->bus, 0x1F801800, 1);
  bus_write8(&machine->bus, 0x1F801803, 0x40);
  bus_write8(&machine->bus, 0x1F801800, 0);
  check((bus_read8(&machine->bus, 0x1F801800) & 0x08) != 0,
        "clrprm empties the fifo");

  // HCLRCTL clears individual INT bits; a partial clear of the acknowledge
  // value 03h leaves the complete value 02h visible.
  machine->cdrom.cause = CDROM_CAUSE_ACK;
  bus_write8(&machine->bus, 0x1F801800, 1);
  bus_write8(&machine->bus, 0x1F801803, 0x01);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE,
        "partial clear leaves the other int bits");
  bus_write8(&machine->bus, 0x1F801803, 0x07);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE,
        "clear all removes the cause");

  bus_write8(&machine->bus, 0x1F801800, 1);
  bus_write8(&machine->bus, 0x1F801802, 0x00);
  check((bus_read8(&machine->bus, 0x1F801803) & 0xE0) == 0xE0,
        "hintmsk reserved bits");
  check((bus_read8(&machine->bus, 0x1F801803) & 0x07) == 0, "hintmsk value");
  bus_write8(&machine->bus, 0x1F801800, 3);
  check((bus_read8(&machine->bus, 0x1F801803) & 0xE0) == 0xE0,
        "hintsts reserved bits");

  bus_write8(&machine->bus, 0x1F801800, 1);
  bus_write8(&machine->bus, 0x1F801802, 0x1F);
  machine->cdrom.motor_on = true;
  machine->cdrom.stat = CDROM_STAT_MOTOR;
  machine->cdrom.position_lba = 7;
  bus_write8(&machine->bus, 0x1F801803, 0x80);
  check((bus_read8(&machine->bus, 0x1F801800) & 3) == 0,
        "chprst resets the bank");
  check(machine->cdrom.motor_on && machine->cdrom.position_lba == 7,
        "chprst keeps the motor and position");
  bus_write8(&machine->bus, 0x1F801800, 1);
  check((bus_read8(&machine->bus, 0x1F801803) & 0x1F) == 0,
        "chprst clears hintmsk");

  arena_destroy(arena);
}

static void test_cdrom_inert() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(bus_read8(&machine->bus, 0x1F801800) == 0, "no image reads zero");
  bus_write8(&machine->bus, 0x1F801800, 3);
  check(bus_read8(&machine->bus, 0x1F801800) == 0, "no image ignores writes");

  arena_destroy(arena);
}

static void cdrom_promote(Machine* machine);

static void test_cdrom_causes() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  u32 const irq2 = 1u << INTERRUPTS_IRQ_CDROM;

  bus_write8(&machine->bus, 0x1F801800, 1);
  bus_write8(&machine->bus, 0x1F801802, 0x1F);
  bus_write8(&machine->bus, 0x1F801800, 0);

  bus_write8(&machine->bus, 0x1F801801, CDROM_CMD_INIT);
  machine->cdrom.command_timer = 0;
  u8 const before_status = machine->cdrom.stat;
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "init acknowledges first");
  check(machine->cdrom.pending_count == 1, "completion waits in the queue");
  check((bus_read16(&machine->bus, 0x1F801070) & irq2) != 0,
        "irq2 raised by the acknowledge");

  bus_write8(&machine->bus, 0x1F801800, 0);
  u8 ack_status = (u8)bus_read8(&machine->bus, 0x1F801801);
  check(ack_status == before_status,
        "init acknowledge reports the status before the transition");

  bus_write8(&machine->bus, 0x1F801800, 1);
  bus_write8(&machine->bus, 0x1F801803, 0x07);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "completion is promoted");
  check((u8)bus_read8(&machine->bus, 0x1F801801) == machine->cdrom.stat,
        "init completion reports the status after the transition");
  machine_step(machine);
  check((bus_read16(&machine->bus, 0x1F801070) & irq2) != 0,
        "irq2 stays asserted for the completion");

  bus_write8(&machine->bus, 0x1F801803, 0x07);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE, "all causes cleared");
  // I_STAT latches: clearing the drive cause does not clear the request.
  check((bus_read16(&machine->bus, 0x1F801070) & irq2) != 0,
        "irq2 stays latched after the drive cause clears");
  bus_write16(&machine->bus, 0x1F801070,
              (u16)((u16)bus_read16(&machine->bus, 0x1F801070) & ~(u16)irq2));
  check((bus_read16(&machine->bus, 0x1F801070) & irq2) == 0,
        "irq2 released by the acknowledge");

  bus_write8(&machine->bus, 0x1F801802, 0x00);
  bus_write8(&machine->bus, 0x1F801800, 0);
  bus_write8(&machine->bus, 0x1F801801, CDROM_CMD_NOP);
  machine->cdrom.command_timer = 0;
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "masked cause is visible");
  check((bus_read16(&machine->bus, 0x1F801070) & irq2) == 0,
        "masked cause does not raise irq2");

  bus_write8(&machine->bus, 0x1F801801, CDROM_CMD_NOP);
  machine->cdrom.command_timer = 0;
  machine_step(machine);
  check(machine->cdrom.busy, "command waits while a cause is visible");
  bus_write8(&machine->bus, 0x1F801800, 1);
  bus_write8(&machine->bus, 0x1F801803, 0x07);
  machine_step(machine);
  check(!machine->cdrom.busy && machine->cdrom.cause == CDROM_CAUSE_ACK,
        "held command runs after the clear");

  arena_destroy(arena);
}

static void cdrom_send_command(Machine* machine, u8 command) {
  bus_write8(&machine->bus, 0x1F801800, 0);
  bus_write8(&machine->bus, 0x1F801801, command);
  // Most tests drive one instruction at a time and are about the response
  // sequence, not the pickup delay.
  machine->cdrom.command_timer = 0;
}

static void cdrom_send_param(Machine* machine, u8 value) {
  bus_write8(&machine->bus, 0x1F801800, 0);
  bus_write8(&machine->bus, 0x1F801802, value);
}

static void cdrom_clear_cause(Machine* machine) {
  bus_write8(&machine->bus, 0x1F801800, 1);
  bus_write8(&machine->bus, 0x1F801803, 0x07);
  bus_write8(&machine->bus, 0x1F801800, 0);
}

static u8 cdrom_result(Machine* machine) {
  return (u8)bus_read8(&machine->bus, 0x1F801801);
}

// The HC05 needs a main-loop pass before the queued response becomes visible.
static void cdrom_promote(Machine* machine) {
  cdrom_step(&machine->cdrom, CDROM_PROMOTE_CYCLES);
}

static void test_cdrom_pickup_delay() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  bus_write8(&machine->bus, 0x1F801800, 0);
  bus_write8(&machine->bus, 0x1F801801, CDROM_CMD_INIT);
  check(machine->cdrom.command_timer ==
            CDROM_INIT_CYCLES + CDROM_DISC_PICKUP_EXTRA,
        "init pickup timer includes the disc extra");
  check(machine->cdrom.cause == CDROM_CAUSE_NONE,
        "init is not acknowledged before pickup");
  cdrom_step(&machine->cdrom, CDROM_INIT_CYCLES + CDROM_DISC_PICKUP_EXTRA);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "init acknowledges after pickup");

  arena_destroy(arena);
}

static void test_cdrom_commands() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_NOP);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "nop acknowledges");
  check(cdrom_result(machine) == machine->cdrom.stat, "nop returns the status");
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE, "nop cause cleared");

  cdrom_send_command(machine, CDROM_CMD_GETPARAM);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getparam acknowledges");
  u8 param[5];
  for (u32 i = 0; i < 5; i++) {
    param[i] = cdrom_result(machine);
  }
  check(param[0] == machine->cdrom.stat && param[1] == machine->cdrom.mode,
        "getparam status and mode");
  check(param[2] == 0 && param[3] == 0 && param[4] == 0,
        "getparam filter and null byte");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x20);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "test 20h acknowledges");
  check(cdrom_result(machine) == 0x95 && cdrom_result(machine) == 0x07 &&
            cdrom_result(machine) == 0x24 && cdrom_result(machine) == 0xC1,
        "test 20h version");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x21);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  u8 switches = cdrom_result(machine);
  check((switches & 0x02) == 0 && (switches & 0x01) != 0,
        "test 21h stopped switches");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x22);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  char region[10] = {};
  for (u32 i = 0; i < 7; i++) {
    region[i] = (char)cdrom_result(machine);
  }
  check(memcmp(region, "for U/C", 7) == 0, "test 22h region string");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->cdrom.region = ConsoleRegion::Europe;
  cdrom_send_param(machine, 0x22);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  for (u32 i = 0; i < 10; i++) {
    region[i] = (char)cdrom_result(machine);
  }
  check(memcmp(region, "for Europe", 10) == 0,
        "test 22h european region string");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->cdrom.region = ConsoleRegion::Japan;
  cdrom_send_param(machine, 0x22);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  for (u32 i = 0; i < 9; i++) {
    region[i] = (char)cdrom_result(machine);
  }
  check(memcmp(region, "for Japan", 9) == 0, "test 22h japanese region string");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x30);
  cdrom_send_command(machine, CDROM_CMD_TEST);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "unknown test subfunction errors");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "test error status");
  check(cdrom_result(machine) == 0x10, "test error byte");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, 0x50);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "unsupported command errors");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "command error status");
  check(cdrom_result(machine) == 0x40, "command error byte");

  arena_destroy(arena);
}

static void cdrom_send_setloc(Machine* machine, u8 minute, u8 second,
                              u8 frame) {
  cdrom_send_param(machine, minute);
  cdrom_send_param(machine, second);
  cdrom_send_param(machine, frame);
  cdrom_send_command(machine, CDROM_CMD_SETLOC);
}

static void test_cdrom_seek_location() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 200 * DISC_USER_DATA_SIZE);
  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 200 * DISC_USER_DATA_SIZE;
  disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = 200;
  disc.lead_out_lba = 200;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x16);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "setloc acknowledges");
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.target_lba == 16, "setloc target");

  cdrom_send_command(machine, CDROM_CMD_SEEKL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "seek acknowledges");
  check((machine->cdrom.stat & CDROM_STAT_SEEKING) != 0, "seeking status");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "seek completes");
  check((machine->cdrom.stat & CDROM_STAT_SEEKING) == 0, "seek bit cleared");
  check(machine->cdrom.position_lba == 16, "seek position");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_GETLOCL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getlocl acknowledges");
  u8 loc[8];
  for (u32 i = 0; i < 8; i++) {
    loc[i] = cdrom_result(machine);
  }
  check(loc[0] == 0x00 && loc[1] == 0x02 && loc[2] == 0x16 && loc[3] == 0x02,
        "getlocl header");
  check(loc[4] == 0 && loc[5] == 0 && loc[6] == 0 && loc[7] == 0,
        "getlocl subheader");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_GETLOCP);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getlocp acknowledges");
  u8 position[8];
  for (u32 i = 0; i < 8; i++) {
    position[i] = cdrom_result(machine);
  }
  check(position[0] == 0x01 && position[1] == 0x01, "getlocp track and index");
  check(position[2] == 0x00 && position[3] == 0x00 && position[4] == 0x16,
        "getlocp relative msf");
  check(position[5] == 0x00 && position[6] == 0x02 && position[7] == 0x16,
        "getlocp absolute msf");

  // RESULT pads the eight-byte response to 16 bytes with zeros, then repeats
  // from the first byte. ps1_docs/cdr/cdromdrive.md, RESULT.
  u8 padding[8];
  for (u32 i = 0; i < 8; i++) {
    padding[i] = cdrom_result(machine);
  }
  check(padding[0] == 0 && padding[7] == 0, "result pads after the response");
  check(cdrom_result(machine) == position[0], "result wraps to the first byte");

  cdrom_clear_cause(machine);
  machine_step(machine);

  // Mid-read GetlocP reports the head position, one sector past the data
  // sector GetlocL still describes. ps1_docs/cdr/cdromdrive.md, GetlocP.
  machine->cdrom.reading = true;
  machine->cdrom.last_data_lba = 16;
  machine->cdrom.position_lba = 17;
  cdrom_send_command(machine, CDROM_CMD_GETLOCP);
  machine_step(machine);
  u8 head[8];
  for (u32 i = 0; i < 8; i++) {
    head[i] = cdrom_result(machine);
  }
  check(head[0] == 0x01 && head[1] == 0x01 && head[7] == 0x17,
        "getlocp reports the head sector during a read");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_setloc(machine, 0x00, 0x05, 0x00);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);
  cdrom_send_command(machine, CDROM_CMD_SEEKL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "seek past the lead-out errors");
  check((cdrom_result(machine) & CDROM_STAT_SEEK_ERROR) != 0,
        "seek error status");
  check(cdrom_result(machine) == 0x04, "seek error byte");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->cdrom.disc.tracks[0].mode = DiscTrackMode::Audio;
  machine->cdrom.position_lba = 0;
  cdrom_send_command(machine, CDROM_CMD_GETLOCL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "getlocl without a data sector errors");
  check((cdrom_result(machine) & CDROM_STAT_ERROR) != 0,
        "getlocl error status");
  check(cdrom_result(machine) == 0x80, "getlocl error byte");

  arena_destroy(arena);
}

static void test_cdrom_toc() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 200 * DISC_USER_DATA_SIZE);
  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 200 * DISC_USER_DATA_SIZE;
  disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  disc.track_count = 14;
  for (u32 i = 0; i < 14; i++) {
    disc.tracks[i].number = (u8)(i + 1);
    disc.tracks[i].mode = i == 0 ? DiscTrackMode::Mode2 : DiscTrackMode::Audio;
    disc.tracks[i].start_lba = i * 10;
    disc.tracks[i].index0_lba = i * 10;
    disc.tracks[i].end_lba = (i + 1) * 10;
    disc.tracks[i].file_offset = i * 10 * DISC_USER_DATA_SIZE;
  }
  disc.tracks[13].end_lba = 200;
  disc.lead_out_lba = 200;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_GETTN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "gettn acknowledges");
  check(cdrom_result(machine) == machine->cdrom.stat, "gettn status");
  check(cdrom_result(machine) == 0x01, "gettn first track");
  check(cdrom_result(machine) == 0x14, "gettn last track");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x02);
  cdrom_send_command(machine, CDROM_CMD_GETTD);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "gettd acknowledges");
  check(cdrom_result(machine) == machine->cdrom.stat, "gettd status");
  check(cdrom_result(machine) == 0x00, "gettd track minute");
  check(cdrom_result(machine) == 0x02, "gettd track second");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x00);
  cdrom_send_command(machine, CDROM_CMD_GETTD);
  machine_step(machine);
  check(cdrom_result(machine) == machine->cdrom.stat, "gettd lead-out status");
  check(cdrom_result(machine) == 0x00, "gettd lead-out minute");
  check(cdrom_result(machine) == 0x04, "gettd lead-out second");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x0F);
  cdrom_send_command(machine, CDROM_CMD_GETTD);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR, "missing track errors");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "missing track status");
  check(cdrom_result(machine) == 0x10, "missing track error byte");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x1A);
  cdrom_send_command(machine, CDROM_CMD_GETTD);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR, "non-bcd track errors");

  arena_destroy(arena);
}

static void test_cdrom_drive_state() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_INIT);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "init acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "init completes");
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE, "init cause cleared");
  check(machine->cdrom.mode == 0x20, "init selects whole-sector mode");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0, "init starts the motor");

  cdrom_send_command(machine, CDROM_CMD_GETPARAM);
  machine_step(machine);
  check(cdrom_result(machine) == machine->cdrom.stat,
        "getparam status after init");
  check(cdrom_result(machine) == 0x20, "getparam mode after init");
  cdrom_result(machine);
  cdrom_result(machine);
  cdrom_result(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x80);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_param(machine, 0x01);
  cdrom_send_param(machine, 0x02);
  cdrom_send_command(machine, CDROM_CMD_SETFILTER);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_GETPARAM);
  machine_step(machine);
  check(cdrom_result(machine) == machine->cdrom.stat,
        "getparam status after setmode");
  check(cdrom_result(machine) == 0x80, "setmode round trip");
  check(cdrom_result(machine) == 0x00, "getparam null byte");
  check(cdrom_result(machine) == 0x01 && cdrom_result(machine) == 0x02,
        "setfilter round trip");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_STOP);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "stop acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "stop completes");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) == 0, "stop clears the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "pause acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "pause completes");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0, "pause keeps the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_MUTE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "mute acknowledges");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_DEMUTE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "demute acknowledges");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_RESET);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "reset acknowledges");

  arena_destroy(arena);
}

// ps1_docs/cdr/cdromdrive.md: MotorOn error paths, Pause during a seek, Init
// coalescing, and the CDDA gate on read commands.
static void test_cdrom_command_edges() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 300 * DISC_USER_DATA_SIZE);
  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 300 * DISC_USER_DATA_SIZE;
  disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  disc.track_count = 2;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = 150;
  disc.tracks[1].number = 2;
  disc.tracks[1].mode = DiscTrackMode::Audio;
  disc.tracks[1].start_lba = 150;
  disc.tracks[1].end_lba = 300;
  disc.lead_out_lba = 300;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  // With the motor off, MotorOn starts the drive and completes.
  cdrom_send_command(machine, CDROM_CMD_MOTORON);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "motoron acknowledges");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0,
        "motoron starts the motor");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "motoron completes");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // While spinning it fails with 20h and leaves the drive alone.
  cdrom_send_command(machine, CDROM_CMD_MOTORON);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "motoron errors while spinning");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "motoron error status");
  check(cdrom_result(machine) == 0x20, "motoron error byte 20h");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0,
        "motoron error keeps the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // After Stop it starts the drive again.
  cdrom_send_command(machine, CDROM_CMD_STOP);
  machine_step(machine);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) == 0, "stop clears the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_MOTORON);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "motoron restarts a stopped drive");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Pause cannot stop a seek, and the seek still reaches its target.
  cdrom_send_setloc(machine, 0x00, 0x02, 0x16);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_SEEKL);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "seek acknowledges");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "pause during a seek errors");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "pause error status");
  check(cdrom_result(machine) == 0x80, "pause error byte 80h");
  check(machine->cdrom.seeking, "pause leaves the seek running");
  cdrom_clear_cause(machine);

  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE,
        "seek completes after a failed pause");
  check(machine->cdrom.position_lba == 16, "seek reached its target");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Once the seek is over, Pause works normally.
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "pause after the seek acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE,
        "pause after the seek completes");
  check((machine->cdrom.stat & (CDROM_STAT_READING | CDROM_STAT_SEEKING)) == 0,
        "pause after the seek clears reading and seeking");
  check((machine->cdrom.stat & CDROM_STAT_MOTOR) != 0,
        "pause after the seek keeps the motor");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // A second Init is dropped while the first completion is still queued.
  cdrom_send_command(machine, CDROM_CMD_INIT);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "init acknowledges");
  check(machine->cdrom.init_pending, "init completion is pending");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_INIT);
  machine_step(machine);
  check(machine->cdrom.pending_count == 0, "repeated init queues nothing");
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE,
        "first init completion is promoted unharmed");
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_NONE,
        "repeated init posts no later response");

  cdrom_send_command(machine, CDROM_CMD_INIT);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "init works again after the completion");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Audio sectors need CDDA enabled in Setmode.
  cdrom_send_setloc(machine, 0x00, 0x04, 0x50);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);
  check(machine->cdrom.target_lba == 200,
        "setloc target lands in the audio track");

  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "read errors on audio without cdda");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "read error status");
  check(cdrom_result(machine) == 0x40, "read error byte 40h");
  check(!machine->cdrom.seeking, "read does not start a seek without cdda");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Double speed (bit 7) alone must not enable audio reads.
  cdrom_send_param(machine, 0x80);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "double speed does not enable cdda");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "double-speed read error status");
  check(cdrom_result(machine) == 0x40, "double-speed read error byte 40h");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // CDDA is Setmode bit 0.
  cdrom_send_param(machine, 0x01);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "read starts with cdda enabled");
  check(machine->cdrom.seeking, "read starts its implicit seek");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // MotorOn during an active read leaves the read alone.
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_MOTORON);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "motoron errors during a read");
  check(cdrom_result(machine) == (u8)(machine->cdrom.stat | CDROM_STAT_ERROR),
        "motoron error status during a read");
  check(cdrom_result(machine) == 0x20, "motoron error byte during a read");
  check(machine->cdrom.seeking && machine->cdrom.read_after_seek,
        "motoron does not stop the read");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // Complete the implicit seek, then a Read without a new Setloc continues.
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  check(machine->cdrom.reading && !machine->cdrom.seeking,
        "implicit seek completes");
  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK,
        "read acknowledges while active");
  check(!machine->cdrom.seeking && machine->cdrom.reading,
        "read continues without a new setloc");
  cdrom_clear_cause(machine);
  machine_step(machine);

  // GetQ returns the Lead-In SubQ for a point.
  cdrom_send_param(machine, 0x01); // ADR=1
  cdrom_send_param(machine, 0x02); // point = track 2
  cdrom_send_command(machine, CDROM_CMD_GETQ);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getq acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "getq completes");
  u8 q[11];
  for (u32 i = 0; i < 11; i++) {
    q[i] = cdrom_result(machine);
  }
  check(q[0] == 0x10 && q[1] == 0x02 && q[2] == 0x01, "getq adr and point");
  check(q[7] == 0x00 && q[8] == 0x04 && q[9] == 0x00, "getq lead-in msf");
  check(q[10] == 0, "getq peak");
  cdrom_clear_cause(machine);
  machine_step(machine);

  arena_destroy(arena);
}

static void test_cdrom_getid() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.region = DiscRegion::America;
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
      .region = ConsoleRegion::America,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_GETID);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "getid acknowledges");
  check(cdrom_result(machine) == machine->cdrom.stat, "getid ack status");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_COMPLETE, "getid completes");

  u8 id[8];
  for (u32 i = 0; i < 8; i++) {
    id[i] = cdrom_result(machine);
  }
  check(id[0] == 0x02 && id[1] == 0x00 && id[2] == 0x20 && id[3] == 0x00,
        "getid response header");
  check(memcmp(id + 4, "SCEA", 4) == 0, "getid american scex");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->region = ConsoleRegion::Europe;
  machine->cdrom.region = ConsoleRegion::Europe;
  cdrom_send_command(machine, CDROM_CMD_GETID);
  machine_step(machine);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  for (u32 i = 0; i < 8; i++) {
    id[i] = cdrom_result(machine);
  }
  check(memcmp(id + 4, "SCEE", 4) == 0, "getid european scex");
  cdrom_clear_cause(machine);
  machine_step(machine);

  machine->region = ConsoleRegion::Japan;
  machine->cdrom.region = ConsoleRegion::Japan;
  cdrom_send_command(machine, CDROM_CMD_GETID);
  machine_step(machine);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  for (u32 i = 0; i < 8; i++) {
    id[i] = cdrom_result(machine);
  }
  check(memcmp(id + 4, "SCEI", 4) == 0, "getid japanese scex");

  arena_destroy(arena);
}

static void test_cdrom_read() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 200 * DISC_USER_DATA_SIZE);
  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 200 * DISC_USER_DATA_SIZE;
  disc.files[0].sector_size = DISC_USER_DATA_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = 200;
  disc.lead_out_lba = 200;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  Cdrom* cdrom = &machine->cdrom;

  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_step(cdrom, 0);
  check(cdrom->cause == CDROM_CAUSE_ACK, "setloc acknowledges before read");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  check(cdrom->cause == CDROM_CAUSE_ACK, "read acknowledges");
  check((cdrom->stat & CDROM_STAT_SEEKING) != 0, "read starts with a seek");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);
  check(cdrom->reading, "read is active");
  check((cdrom->stat & CDROM_STAT_READING) != 0, "reading status bit");

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES - 1);
  check(cdrom->cause == CDROM_CAUSE_NONE, "no sector before the period");
  cdrom_step(cdrom, 1);
  check(cdrom->cause == CDROM_CAUSE_DATA, "data ready at the sector period");
  check(cdrom->last_data_lba == 0 && cdrom->position_lba == 1,
        "first sector position");
  check(cdrom->data_len == DISC_USER_DATA_SIZE && cdrom->data_pending,
        "sector staged");

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA,
        "the pending data cause stays visible");
  check(cdrom->position_lba == 2, "the skipped sector advances the position");
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->position_lba == 3,
        "a second skipped sector advances the position again");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA, "the next sector is delivered");
  check(cdrom->last_data_lba == 3, "newest sector delivered");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(cdrom, 0);
  check(cdrom->cause == CDROM_CAUSE_ACK, "pause acknowledges");
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  check(cdrom->cause == CDROM_CAUSE_COMPLETE, "pause completes");
  cdrom_clear_cause(machine);
  check(!cdrom->reading && (cdrom->stat & CDROM_STAT_READING) == 0,
        "pause stops reading");

  cdrom_send_param(machine, 0x80);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES / 2 - 1);
  check(cdrom->cause == CDROM_CAUSE_NONE, "double speed waits half a period");
  cdrom_step(cdrom, 1);
  check(cdrom->cause == CDROM_CAUSE_DATA,
        "double speed delivers at half a period");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);

  cdrom_send_param(machine, 0x00);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);

  cdrom_send_setloc(machine, 0x00, 0x04, 0x49); // LBA 199
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 199,
        "last sector before the lead-out");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_END, "end cause at the lead-out");
  check(!cdrom->reading, "reading stops at the lead-out");

  arena_destroy(arena);
}

static void test_cdrom_data_window() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  Cdrom* cdrom = &machine->cdrom;

  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    cdrom->data[i] = (u8)i;
  }
  cdrom->data_len = DISC_USER_DATA_SIZE;
  cdrom->data_pending = true;
  cdrom->data_pos = 0;
  cdrom->data_request = false;

  bus_write8(&machine->bus, 0x1F801800, 0);
  bus_write8(&machine->bus, 0x1F801803, 0x80); // BFRD
  check((bus_read8(&machine->bus, 0x1F801800) & 0x40) != 0,
        "drqsts after bfrd");
  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    check((u8)bus_read8(&machine->bus, 0x1F801802) == (u8)i, "data byte order");
  }
  check((bus_read8(&machine->bus, 0x1F801800) & 0x40) == 0,
        "drqsts clears at the end");
  check((u8)bus_read8(&machine->bus, 0x1F801802) ==
            cdrom->data[DISC_USER_DATA_SIZE - 8],
        "2048 mode pad byte");

  for (u32 i = 0; i < DISC_DATA_WINDOW_SIZE; i++) {
    cdrom->data[i] = (u8)(i * 3u);
  }
  cdrom->data_len = DISC_DATA_WINDOW_SIZE;
  cdrom->data_pending = true;
  cdrom->data_pos = 0;
  cdrom->data_request = false;

  bus_write8(&machine->bus, 0x1F801803, 0x80);
  check((bus_read8(&machine->bus, 0x1F801800) & 0x40) != 0,
        "drqsts for the whole sector");
  u32 word = bus_read32(&machine->bus, 0x1F801802);
  check((u8)word == cdrom->data[0] && (u8)(word >> 8) == cdrom->data[1] &&
            (u8)(word >> 16) == cdrom->data[2] &&
            (u8)(word >> 24) == cdrom->data[3],
        "word read returns four successive bytes");
  check((u8)bus_read8(&machine->bus, 0x1F801802) == cdrom->data[4],
        "word read advanced the cursor by four");
  for (u32 i = 5; i < DISC_DATA_WINDOW_SIZE; i++) {
    bus_read8(&machine->bus, 0x1F801802);
  }
  check((bus_read8(&machine->bus, 0x1F801800) & 0x40) == 0,
        "drqsts clears at the end of the whole sector");
  check((u8)bus_read8(&machine->bus, 0x1F801802) ==
            cdrom->data[DISC_DATA_WINDOW_SIZE - 4],
        "2340 mode pad byte");

  arena_destroy(arena);
}

static void test_cdrom_xa_filter() {
  Arena* arena = arena_create(64 << 20);
  u32 const sector_count = 8;
  u8* data = push_array(arena, u8, sector_count * DISC_SECTOR_SIZE);
  for (u32 i = 0; i < sector_count; i++) {
    u8* sector = data + i * DISC_SECTOR_SIZE;
    sector[15] = 2;
  }
  data[1 * DISC_SECTOR_SIZE + 16] = 0;    // file 0
  data[1 * DISC_SECTOR_SIZE + 17] = 0;    // channel 0
  data[1 * DISC_SECTOR_SIZE + 18] = 0x64; // audio + real-time
  data[2 * DISC_SECTOR_SIZE + 16] = 1;    // file 1
  data[2 * DISC_SECTOR_SIZE + 17] = 2;    // channel 2
  data[2 * DISC_SECTOR_SIZE + 18] = 0x64;

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = sector_count * DISC_SECTOR_SIZE;
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = sector_count;
  disc.lead_out_lba = sector_count;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  Cdrom* cdrom = &machine->cdrom;

  // XA mode consumes real-time audio sectors without a host cause.
  cdrom_send_param(machine, 0x40);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 0,
        "data sector arrives");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_NONE && cdrom->position_lba == 2,
        "real-time XA sector is consumed");
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_NONE && cdrom->position_lba == 3,
        "second real-time XA sector is consumed");
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 3,
        "data after XA sectors arrives");
  cdrom_clear_cause(machine);

  // Filtering drops non-matching real-time sectors and keeps data.
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_param(machine, 0x08);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_param(machine, 0x01);
  cdrom_send_param(machine, 0x02);
  cdrom_send_command(machine, CDROM_CMD_SETFILTER);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 0,
        "filter data sector");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_NONE, "filter mismatch is dropped");
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 2,
        "filter match is delivered");
  cdrom_clear_cause(machine);

  // Without XA mode or filtering, real-time sectors reach the host.
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_param(machine, 0x00);
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  cdrom_step(cdrom, 0);
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SEEK_CYCLES);

  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 0,
        "plain data sector");
  cdrom_clear_cause(machine);
  cdrom_step(cdrom, CDROM_SECTOR_CYCLES);
  check(cdrom->cause == CDROM_CAUSE_DATA && cdrom->last_data_lba == 1,
        "real-time sector reaches the host without XA or filtering");

  arena_destroy(arena);
}

static void test_cdrom_dma() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);
  Cdrom* cdrom = &machine->cdrom;

  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    cdrom->data[i] = (u8)(i ^ 0x5Au);
  }
  cdrom->data_len = DISC_USER_DATA_SIZE;
  cdrom->data_pending = true;
  cdrom->data_pos = 0;
  cdrom->data_request = false;

  bus_write8(&machine->bus, 0x1F801800, 0);
  bus_write8(&machine->bus, 0x1F801803, 0x80); // BFRD

  bus_write32(&machine->bus, 0x1F8010F0, DMA_DPCR_RESET | 0x00008000u);
  bus_write32(&machine->bus, 0x1F8010F4, 0x00880000u);
  bus_write32(&machine->bus, 0x1F8010B0, 0x00100000u); // D3_MADR
  bus_write32(&machine->bus, 0x1F8010B4, 512u);        // D3_BCR, manual words
  bus_write32(&machine->bus, 0x1F8010B8, 0x11000000u); // start, device to RAM

  dma_run_pending(machine);
  for (u32 i = 0; i < DISC_USER_DATA_SIZE; i++) {
    check(machine->bus.ram[0x100000 + i] == (u8)(i ^ 0x5Au),
          "cdrom dma byte order");
  }
  check((machine->dma.channel[DMA_CHANNEL_CDROM].chcr & DMA_CHCR_START) == 0,
        "cdrom dma clears start");
  check(machine->dma.channel[DMA_CHANNEL_CDROM].madr == 0x00100000u,
        "cdrom burst dma leaves madr at the written address");
  check(machine->dma.channel[DMA_CHANNEL_CDROM].bcr == 512u,
        "cdrom burst dma leaves bcr at the written value");
  check((machine->dma.interrupt & (1u << (24 + DMA_CHANNEL_CDROM))) != 0,
        "cdrom dma raises the channel flag");
  check(!cdrom->data_request, "cdrom dma drains the window");

  // Starting with no prepared data completes and releases the channel.
  bus_write32(&machine->bus, 0x1F8010B0, 0x00101000u);
  bus_write32(&machine->bus, 0x1F8010B4, 4u);
  bus_write32(&machine->bus, 0x1F8010B8, 0x11000000u);
  dma_run_pending(machine);
  check((machine->dma.channel[DMA_CHANNEL_CDROM].chcr & DMA_CHCR_START) == 0,
        "empty cdrom dma releases the channel");
  check(machine->dma.cdrom_underflow_reported,
        "empty cdrom dma reports a diagnostic");

  arena_destroy(arena);
}

struct CdFake {
  s16 left;
  s16 right;
};

struct CdSink {
  s16 frames[8][2];
  u32 count;
};

static void cd_fake_frame(void* ctx, s16* left, s16* right) {
  CdFake* fake = (CdFake*)ctx;
  *left = fake->left;
  *right = fake->right;
}

static void cd_sink_push(void* ctx, s16 const* frames, u32 count) {
  CdSink* sink = (CdSink*)ctx;
  for (u32 i = 0; i < count && sink->count < 8; i++) {
    sink->frames[sink->count][0] = frames[i * 2];
    sink->frames[sink->count][1] = frames[i * 2 + 1];
    sink->count++;
  }
}

static void test_cdrom_xa_decode() {
  Arena* arena = arena_create(64 << 20);
  u8* data = push_array(arena, u8, 8 * DISC_SECTOR_SIZE);
  mem_zero(data, (iz)(8 * DISC_SECTOR_SIZE));
  for (u32 s = 0; s < 8; s++) {
    u8* raw = data + (iz)s * DISC_SECTOR_SIZE;
    raw[12] = 0;
    raw[13] = 2;
    raw[14] = 0;
    raw[15] = 2;
    raw[16] = 1;
    raw[17] = 1;
    raw[18] = 0x64; // audio + real-time + form 2
    raw[19] = 0x01; // stereo, 37.8 kHz, 4-bit
    raw[20] = raw[16];
    raw[21] = raw[17];
    raw[22] = raw[18];
    raw[23] = raw[19];
    for (u32 portion = 0; portion < 18; portion++) {
      u8* p = raw + 24 + (iz)portion * 128;
      for (u32 i = 16; i < 128; i++) {
        p[i] = 0x11; // nibble 1 in both channels
      }
    }
  }

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = data;
  disc.files[0].map.size = 8 * DISC_SECTOR_SIZE;
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode2;
  disc.tracks[0].end_lba = 8;
  disc.lead_out_lba = 8;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_param(machine, 0x40); // XA-ADPCM on
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "xa read acknowledges");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  cdrom_step(&machine->cdrom, CDROM_SECTOR_CYCLES);

  check(machine->cdrom.xa_active, "xa sector decodes");
  check((bus_read8(&machine->bus, 0x1F801800) & 0x04) != 0, "xa sets ADPBUSY");
  check(machine->cdrom.cause == CDROM_CAUSE_NONE, "xa produces no data-ready");
  // The stream primes one sector of lag before the first sector plays.
  bool primed_silent = true;
  for (u32 i = 0; i < CDROM_XA_PRIME_FRAMES; i++) {
    s16 prime_left = 0;
    s16 prime_right = 0;
    cdrom_cdda_frame(&machine->cdrom, &prime_left, &prime_right);
    primed_silent = primed_silent && prime_left == 0 && prime_right == 0;
  }
  check(primed_silent, "xa stream primes silence before first sector");

  s16 left = 0;
  s16 right = 0;
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == 4096 && right == 4096, "xa first sample");

  arena_destroy(arena);
}

// Builds a machine reading a disc of stereo 37.8 kHz XA sectors (filter 0,
// header shift/filter 0) whose every data nibble is `nibbles[i]`, so sector i
// decodes to the constant sample nibbles[i] << 12. XA mode is on and a ReadN
// is running from LBA 0; sectors arrive one per CDROM_SECTOR_CYCLES step.
static Machine* xa_queue_machine(Arena* arena, u8 const* nibbles,
                                 u32 sector_count) {
  u8* data = push_array(arena, u8, (iz)sector_count * DISC_SECTOR_SIZE);
  mem_zero(data, (iz)sector_count * DISC_SECTOR_SIZE);
  for (u32 s = 0; s < sector_count; s++) {
    u8* raw = data + (iz)s * DISC_SECTOR_SIZE;
    raw[12] = 0;
    raw[13] = 2;
    raw[14] = (u8)s; // BCD frame, sectors stay below 10 here
    raw[15] = 2;
    raw[16] = 1;
    raw[17] = 1;
    raw[18] = 0x64; // audio + real-time + form 2
    raw[19] = 0x01; // stereo, 37.8 kHz, 4-bit
    raw[20] = raw[16];
    raw[21] = raw[17];
    raw[22] = raw[18];
    raw[23] = raw[19];
    u8 const nibble = (u8)(nibbles[s] | (nibbles[s] << 4));
    for (u32 portion = 0; portion < 18; portion++) {
      u8* p = raw + 24 + (iz)portion * 128;
      for (u32 i = 16; i < 128; i++) {
        p[i] = nibble;
      }
    }
  }

  Disc* disc = push_struct(arena, Disc);
  disc->present = true;
  disc->file_count = 1;
  disc->files[0].map.data = data;
  disc->files[0].map.size = (iz)sector_count * DISC_SECTOR_SIZE;
  disc->files[0].sector_size = DISC_SECTOR_SIZE;
  disc->track_count = 1;
  disc->tracks[0].number = 1;
  disc->tracks[0].mode = DiscTrackMode::Mode2;
  disc->tracks[0].end_lba = sector_count;
  disc->lead_out_lba = sector_count;

  MachineConfig config{
      .disc = disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_param(machine, 0x40); // XA-ADPCM on
  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  machine_step(machine);
  cdrom_clear_cause(machine);
  machine_step(machine);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x00);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_READN);
  machine_step(machine);
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  return machine;
}

static s16 xa_consume_frame(Machine* machine) {
  s16 left = 0;
  s16 right = 0;
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == right, "xa frame channels match");
  return left;
}

// A full-rate stereo XA sector (2016 samples at 37.8 kHz) resamples to
// exactly 2352 output frames at 44.1 kHz.
static u32 const XA_TEST_SECTOR_FRAMES = 2352;

static void test_cdrom_xa_burst_consumption() {
  u8 const nibbles[4] = {1, 2, 3, 4};

  // Burst: both sectors delivered before any frame is consumed.
  Arena* arena = arena_create(64 << 20);
  Machine* burst = xa_queue_machine(arena, nibbles, 4);
  cdrom_step(&burst->cdrom, CDROM_SECTOR_CYCLES);
  cdrom_step(&burst->cdrom, CDROM_SECTOR_CYCLES);
  check(burst->cdrom.xa_queue.count == 2,
        "two xa sectors queued before consumption");
  check(burst->cdrom.xa_prime == CDROM_XA_PRIME_FRAMES,
        "stream start primes one sector of lag");
  for (u32 i = 0; i < CDROM_XA_PRIME_FRAMES; i++) {
    check(xa_consume_frame(burst) == 0, "priming frames are silence");
  }

  u32 mismatches = 0;
  s16 boundary = 0;
  for (u32 i = 0; i < 2 * XA_TEST_SECTOR_FRAMES; i++) {
    s16 frame = xa_consume_frame(burst);
    if (i == XA_TEST_SECTOR_FRAMES) {
      boundary = frame;
    }
    s16 expected =
        (s16)((i < XA_TEST_SECTOR_FRAMES ? nibbles[0] : nibbles[1]) << 12);
    if (frame != expected) {
      mismatches++;
    }
  }
  check(mismatches == 0,
        "burst frames are sector 1 then sector 2 with no gap or skip");
  check(boundary == (s16)(nibbles[1] << 12),
        "sector boundary lands at frame 2352");
  arena_destroy(arena);

  // Interleaved: the same sectors consumed at delivery pace agree.
  Arena* arena2 = arena_create(64 << 20);
  Machine* paced = xa_queue_machine(arena2, nibbles, 4);
  mismatches = 0;
  for (u32 s = 0; s < 2; s++) {
    cdrom_step(&paced->cdrom, CDROM_SECTOR_CYCLES);
    // Priming happens once at stream start, not on later idle enqueues.
    u32 const prime_frames = s == 0 ? CDROM_XA_PRIME_FRAMES : 0;
    for (u32 i = 0; i < prime_frames; i++) {
      if (xa_consume_frame(paced) != 0) {
        mismatches++;
      }
    }
    for (u32 i = 0; i < XA_TEST_SECTOR_FRAMES; i++) {
      if (xa_consume_frame(paced) != (s16)(nibbles[s] << 12)) {
        mismatches++;
      }
    }
  }
  check(mismatches == 0, "paced consumption matches burst consumption");
  arena_destroy(arena2);
}

static void test_cdrom_xa_queue_overflow() {
  u8 const nibbles[8] = {1, 2, 3, 4, 5, 6, 7, 1};
  Arena* arena = arena_create(64 << 20);
  Machine* machine = xa_queue_machine(arena, nibbles, 8);

  // Start sector 1 playing, then deliver five more sectors: the queue
  // (depth 4) drops the oldest queued sector (nibble 2) to fit nibble 6.
  cdrom_step(&machine->cdrom, CDROM_SECTOR_CYCLES);
  for (u32 i = 0; i < CDROM_XA_PRIME_FRAMES; i++) {
    check(xa_consume_frame(machine) == 0, "priming frames are silence");
  }
  check(xa_consume_frame(machine) == (s16)(nibbles[0] << 12),
        "first sector starts playing");
  for (u32 i = 0; i < 5; i++) {
    cdrom_step(&machine->cdrom, CDROM_SECTOR_CYCLES);
  }
  check(machine->cdrom.xa_queue.count == CDROM_XA_QUEUE_SECTORS,
        "queue stays at capacity");

  u32 mismatches = 0;
  u32 consumed = 1; // the frame consumed above to start sector 1
  while (consumed < XA_TEST_SECTOR_FRAMES) {
    if (xa_consume_frame(machine) != (s16)(nibbles[0] << 12)) {
      mismatches++;
    }
    consumed++;
  }
  check(mismatches == 0,
        "playing sector is not overwritten when the queue overflows");
  check(xa_consume_frame(machine) == (s16)(nibbles[2] << 12),
        "oldest queued sector was dropped, next surviving sector plays");

  arena_destroy(arena);
}

static void test_cdrom_xa_queue_clear() {
  u8 const nibbles[4] = {1, 2, 3, 4};

  // Pause discards the queued sector.
  Arena* arena = arena_create(64 << 20);
  Machine* machine = xa_queue_machine(arena, nibbles, 4);
  cdrom_step(&machine->cdrom, CDROM_SECTOR_CYCLES);
  check(machine->cdrom.xa_queue.count == 1, "xa sector queued before pause");
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_step(&machine->cdrom, 0);
  check(!machine->cdrom.xa_active && machine->cdrom.xa_queue.count == 0,
        "pause clears queued xa audio");
  bool silent = true;
  for (u32 i = 0; i < 4; i++) {
    silent = silent && xa_consume_frame(machine) == 0;
  }
  check(silent, "no pre-pause xa frames are supplied after pause");
  arena_destroy(arena);

  // A plain seek discards queued audio; the next read plays the new sector.
  Arena* arena2 = arena_create(64 << 20);
  Machine* seeker = xa_queue_machine(arena2, nibbles, 4);
  cdrom_step(&seeker->cdrom, CDROM_SECTOR_CYCLES);

  cdrom_send_setloc(seeker, 0x00, 0x02, 0x02);
  cdrom_promote(seeker);
  cdrom_clear_cause(seeker);
  cdrom_send_command(seeker, CDROM_CMD_SEEKL);
  machine_step(seeker);
  cdrom_clear_cause(seeker);
  cdrom_step(&seeker->cdrom, CDROM_SEEK_CYCLES);
  cdrom_promote(seeker);
  cdrom_clear_cause(seeker);
  check(seeker->cdrom.xa_queue.count == 0 && seeker->cdrom.xa_prime == 0,
        "seek completion clears queued xa audio and priming");

  cdrom_send_command(seeker, CDROM_CMD_READN);
  machine_step(seeker);
  cdrom_clear_cause(seeker);
  cdrom_step(&seeker->cdrom, CDROM_SEEK_CYCLES);
  cdrom_step(&seeker->cdrom, CDROM_SECTOR_CYCLES);
  for (u32 i = 0; i < CDROM_XA_PRIME_FRAMES; i++) {
    check(xa_consume_frame(seeker) == 0, "post-seek stream primes silence");
  }
  check(xa_consume_frame(seeker) == (s16)(nibbles[2] << 12),
        "post-seek read plays the sector at the seek target");

  arena_destroy(arena2);
}

static void test_cdda_playback() {
  Arena* arena = arena_create(64 << 20);
  u8 sectors[12 * DISC_SECTOR_SIZE];
  mem_zero(sectors, (iz)sizeof(sectors));
  for (u32 frame = 0; frame < 588u * 2u; frame++) {
    s16 left = (s16)(frame + 1u);
    s16 right = (s16)(-(s32)(frame + 1u));
    iz base = (iz)10 * DISC_SECTOR_SIZE + (iz)frame * 4;
    sectors[base + 0] = (u8)(left & 0xFF);
    sectors[base + 1] = (u8)((u16)left >> 8);
    sectors[base + 2] = (u8)(right & 0xFF);
    sectors[base + 3] = (u8)((u16)right >> 8);
  }

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = sectors;
  disc.files[0].map.size = (iz)sizeof(sectors);
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 2;
  disc.tracks[0].number = 1;
  disc.tracks[0].mode = DiscTrackMode::Mode1;
  disc.tracks[0].start_lba = 0;
  disc.tracks[0].end_lba = 10;
  disc.tracks[0].file_index = 0;
  disc.tracks[1].number = 2;
  disc.tracks[1].mode = DiscTrackMode::Audio;
  disc.tracks[1].start_lba = 10;
  disc.tracks[1].end_lba = 12;
  disc.tracks[1].file_offset = 10 * DISC_SECTOR_SIZE;
  disc.tracks[1].file_index = 0;
  disc.lead_out_lba = 12;
  disc.region = DiscRegion::America;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_send_param(machine, 0x02); // auto-pause at the end of the track
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "setmode acknowledges");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PLAY);
  cdrom_send_param(machine, 0x01); // data track
  cdrom_promote(machine);
  check(!machine->cdrom.playing, "play of a data track is rejected");
  check(machine->cdrom.cause == CDROM_CAUSE_ERROR,
        "data track reports an error");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PLAY);
  cdrom_send_param(machine, 0x02); // track 2
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "play acknowledges");
  check(machine->cdrom.seeking, "play seeks before playing");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  check(machine->cdrom.playing, "cdda playback starts");
  check((machine->cdrom.stat & CDROM_STAT_PLAYING) != 0,
        "cdda reports playing");

  s16 left = 0;
  s16 right = 0;
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == 1 && right == -1, "cdda first frame");
  for (u32 i = 1; i < 588; i++) {
    cdrom_cdda_frame(&machine->cdrom, &left, &right);
  }
  check(left == 588 && right == -588, "cdda last frame of the sector");
  check(machine->cdrom.position_lba == 11, "cdda advances to the next sector");

  cdrom_send_command(machine, CDROM_CMD_MUTE);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == 0 && right == 0 && machine->cdrom.playing,
        "mute silences playback");
  cdrom_send_command(machine, CDROM_CMD_DEMUTE);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);

  // Swap channels with the CD matrix.
  bus_write8(&machine->bus, 0x1F801800, 2);
  bus_write8(&machine->bus, 0x1F801802, 0x00); // ATV0
  bus_write8(&machine->bus, 0x1F801803, 0x80); // ATV1
  bus_write8(&machine->bus, 0x1F801800, 3);
  bus_write8(&machine->bus, 0x1F801801, 0x00); // ATV2
  bus_write8(&machine->bus, 0x1F801802, 0x80); // ATV3
  bus_write8(&machine->bus, 0x1F801800, 0);
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(left == -590 && right == 590, "cdda matrix swaps channels");

  // Drain to the end of the track (1176 frames total).
  for (u32 i = 0; i < 586; i++) {
    cdrom_cdda_frame(&machine->cdrom, &left, &right);
  }
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  check(!machine->cdrom.playing, "cdda stops at the end of the track");
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_END, "auto-pause reports the end");
  cdrom_clear_cause(machine);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x11);
  cdrom_promote(machine);
  cdrom_clear_cause(machine);
  cdrom_send_command(machine, CDROM_CMD_PLAY);
  cdrom_promote(machine);
  check(machine->cdrom.seeking, "play without a track uses the setloc seek");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  check(machine->cdrom.playing && machine->cdrom.position_lba == 11,
        "play starts at the pending setloc position");
  cdrom_send_command(machine, CDROM_CMD_PAUSE);
  cdrom_promote(machine);
  check(!machine->cdrom.playing, "pause stops cdda playback");

  arena_destroy(arena);
}

static void test_cdrom_play_report() {
  Arena* arena = arena_create(16 << 20);
  u8 sectors[3 * DISC_SECTOR_SIZE];
  mem_zero(sectors, (iz)sizeof(sectors));

  Disc disc{};
  disc.present = true;
  disc.file_count = 1;
  disc.files[0].map.data = sectors;
  disc.files[0].map.size = (iz)sizeof(sectors);
  disc.files[0].sector_size = DISC_SECTOR_SIZE;
  disc.track_count = 1;
  disc.tracks[0].number = 2;
  disc.tracks[0].mode = DiscTrackMode::Audio;
  disc.tracks[0].start_lba = 0;
  disc.tracks[0].end_lba = 3;
  disc.tracks[0].index0_lba = 0;
  disc.tracks[0].file_index = 0;
  disc.lead_out_lba = 3;

  MachineConfig config{
      .disc = &disc,
  };
  Machine* machine = machine_create(arena, config);

  cdrom_send_command(machine, CDROM_CMD_SETMODE);
  cdrom_send_param(machine, 0x04); // report interrupt
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "report setmode acknowledges");
  cdrom_clear_cause(machine);

  cdrom_send_setloc(machine, 0x00, 0x02, 0x00); // absolute 00:02:00 is LBA 0
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "report setloc acknowledges");
  cdrom_clear_cause(machine);

  cdrom_send_command(machine, CDROM_CMD_PLAY);
  cdrom_promote(machine);
  check(machine->cdrom.cause == CDROM_CAUSE_ACK, "report play acknowledges");
  cdrom_clear_cause(machine);
  cdrom_step(&machine->cdrom, CDROM_SEEK_CYCLES);
  check(machine->cdrom.playing, "report playback starts");

  s16 left = 0;
  s16 right = 0;
  cdrom_cdda_frame(&machine->cdrom, &left, &right);
  cdrom_step(&machine->cdrom, CDROM_INTERRUPT_SPACING);
  check(machine->cdrom.cause == CDROM_CAUSE_DATA,
        "play report is a data-ready cause");
  u8 report[8];
  for (u32 i = 0; i < 8; i++) {
    report[i] = cdrom_result(machine);
  }
  check((report[0] & CDROM_STAT_PLAYING) != 0,
        "play report carries the playing status");
  check(report[1] == 0x02 && report[2] == 0x01, "play report track and index");
  check(report[3] == 0x00 && report[4] == 0x02 && report[5] == 0x00,
        "play report absolute msf");
  check(report[6] == 0 && report[7] == 0, "play report peak");

  arena_destroy(arena);
}

struct SpuDiffCapture {
  s16 samples[2048 * 2];
  u32 frames;
};

static void spu_diff_push(void* ctx, s16 const* frames, u32 frame_count) {
  SpuDiffCapture* cap = (SpuDiffCapture*)ctx;
  CHECK(cap->frames + frame_count <= 2048);
  mem_copy(cap->samples + (iz)cap->frames * 2, frames,
           (iz)frame_count * 2 * (iz)sizeof(s16));
  cap->frames += frame_count;
}

struct SpuDiffCd {
  u32 index;
};

static void spu_diff_cd_frame(void* ctx, s16* left, s16* right) {
  SpuDiffCd* cd = (SpuDiffCd*)ctx;
  u32 n = cd->index++;
  *left = (s16)(n * 40503u);
  *right = (s16)(n * 25173u);
}

static void spu_diff_cd_block(void* ctx, s16* interleaved, u32 frames) {
  SpuDiffCd* cd = (SpuDiffCd*)ctx;
  for (u32 i = 0; i < frames; i++) {
    u32 n = cd->index++;
    interleaved[i * 2] = (s16)(n * 40503u);
    interleaved[i * 2 + 1] = (s16)(n * 25173u);
  }
}

static bool spu_diff_state_equal(Spu const* a, Spu const* b) {
  return memcmp(a->regs, b->regs, sizeof(a->regs)) == 0 &&
         memcmp(a->voice, b->voice, sizeof(a->voice)) == 0 &&
         memcmp(a->voice_hot, b->voice_hot, sizeof(a->voice_hot)) == 0 &&
         a->cycle_accum == b->cycle_accum && a->control == b->control &&
         a->status == b->status && a->transfer_busy == b->transfer_busy &&
         a->irq == b->irq && a->irq_line == b->irq_line &&
         a->transfer_address == b->transfer_address &&
         a->transfer_current == b->transfer_current &&
         a->fifo_count == b->fifo_count &&
         memcmp(a->fifo, b->fifo, sizeof(a->fifo)) == 0 &&
         a->noise_lfsr == b->noise_lfsr &&
         a->noise_sample == b->noise_sample &&
         a->noise_counter == b->noise_counter &&
         a->noise_divisor == b->noise_divisor &&
         a->pmon_mask == b->pmon_mask && a->noise_mask == b->noise_mask &&
         a->stage_frames == b->stage_frames &&
         memcmp(a->stage, b->stage,
                (iz)a->stage_frames * 2 * (iz)sizeof(s16)) == 0 &&
         a->active_mask == b->active_mask &&
         a->pending_mask == b->pending_mask &&
         a->sweep_mask == b->sweep_mask;
}

static void test_spu_block_differential() {
  Arena* arena = arena_create(8 << 20);
  SpuDiffCapture cap_fast{};
  SpuDiffCapture cap_ref{};
  SpuAudioSink sink_fast{
      .push = spu_diff_push,
      .ctx = &cap_fast,
  };
  SpuAudioSink sink_ref{
      .push = spu_diff_push,
      .ctx = &cap_ref,
  };
  Spu fast{};
  Spu ref{};
  spu_init(&fast, push_array(arena, u8, SPU_RAM_SIZE), &sink_fast);
  spu_init(&ref, fast.ram, &sink_ref);

  for (u32 trial = 0; trial < 12; trial++) {
    cap_fast = {};
    cap_ref = {};
    spu_reset(&fast);
    spu_reset(&ref);
    fast.sink = &sink_fast;
    ref.sink = &sink_ref;
    fast.ram = ref.ram;
    fast.cd_source = {};
    ref.cd_source = {};

    u32 rng = 0x1234567u + trial * 0x9E3779B9u;
    for (u32 i = 0; i < SPU_RAM_SIZE; i++) {
      rng = rng * 1664525u + 1013904223u;
      fast.ram[i] = (u8)(rng >> 24);
    }
    for (u32 v = 0; v < 4; v++) {
      u8* base = fast.ram + (iz)v * 1024;
      for (u32 block = 0; block < 16; block++) {
        u8* b = base + block * 16;
        u32 shift = (block + v + trial) % 16u;
        u32 filter = (block + v * 2u + trial) % 5u;
        b[0] = (u8)(shift | (filter << 4));
        b[1] = block == 0
                   ? (u8)SPU_ADPCM_LOOP_START
                   : (block == 15
                          ? (u8)(SPU_ADPCM_LOOP_END | SPU_ADPCM_LOOP_REPEAT)
                          : 0u);
      }
    }

    for (u32 v = 0; v < 4; v++) {
      u32 const base = v * SPU_VOICE_REG_SIZE;
      spu_write(&fast, base + SPU_VOICE_VOLL * 2u,
                (u16)(0x1800u + (v & 3u) * 0x200u), 2);
      spu_write(&fast, base + SPU_VOICE_VOLR * 2u,
                (u16)(0x1000u + ((trial + v) & 3u) * 0x300u), 2);
      spu_write(&fast, base + SPU_VOICE_PITCH * 2u,
                (u16)(0x0C00u + ((trial + v) & 7u) * 0x100u), 2);
      spu_write(&fast, base + SPU_VOICE_SSA * 2u, (u16)(v * 128u), 2);
      spu_write(&fast, base + SPU_VOICE_ADSR1 * 2u,
                (u16)((trial + v) & 0x0Fu | ((v + 1u) << 4) |
                      ((v & 3u) << 8) | (9u << 10) |
                      (((trial >> v) & 1u) << 15)),
                2);
      spu_write(&fast, base + SPU_VOICE_ADSR2 * 2u,
                (u16)(0x10u | ((trial & 3u) << 6) | (0x10u << 8)),
                2);
    }
    if (trial & 1) {
      spu_write(&fast, SPU_OFFSET_PMON0, 0x0002u, 2);
      spu_write(&fast, SPU_OFFSET_PMON1, 0u, 2);
    }
    if (trial & 2) {
      spu_write(&fast, SPU_OFFSET_NON0, 0x0004u, 2);
      spu_write(&fast, SPU_OFFSET_NON1, 0u, 2);
    }
    if (trial & 4) {
      spu_write(&fast, 1 * SPU_VOICE_REG_SIZE + SPU_VOICE_VOLL * 2u,
                (u16)(0x8000u | (12u << 2)), 2);
    }
    spu_write(&fast, SPU_OFFSET_MVOLL, 0x3FFFu, 2);
    spu_write(&fast, SPU_OFFSET_MVOLR, 0x3FFFu, 2);
    if (trial & 8) {
      spu_write(&fast, SPU_OFFSET_AVOLL, 0x7FFFu, 2);
      spu_write(&fast, SPU_OFFSET_AVOLR, 0x7FFFu, 2);
    }
    spu_write(&fast, SPU_OFFSET_SPUCNT, (trial & 8) ? 0xC001u : 0xC000u,
              2);
    spu_write(&fast, SPU_OFFSET_KON0, 0x000Fu, 2);
    if (trial % 3 == 0) {
      // Same-sample KON/KOF cancellation must match scalar pending order.
      spu_write(&fast, SPU_OFFSET_KOF0, 0x0008u, 2);
    }

    SpuDiffCd cd_fast{};
    SpuDiffCd cd_ref{};
    if (trial & 8) {
      fast.cd_source.frame = spu_diff_cd_frame;
      fast.cd_source.frame_block = spu_diff_cd_block;
      fast.cd_source.ctx = &cd_fast;
    }
    mem_copy(&ref, &fast, (iz)sizeof(Spu));
    ref.sink = &sink_ref;
    if (trial & 8) {
      ref.cd_source.ctx = &cd_ref;
    } else {
      fast.cd_source.frame = nullptr;
      fast.cd_source.frame_block = nullptr;
      fast.cd_source.ctx = nullptr;
    }

    u32 frames = 61u + trial * 37u;
    spu_advance_frames(&fast, frames);
    spu_test_advance_frames_reference(&ref, frames);
    check(cap_fast.frames == cap_ref.frames,
          "spu block frame count matches scalar");
    check(memcmp(cap_fast.samples, cap_ref.samples,
                 (iz)cap_fast.frames * 2 * (iz)sizeof(s16)) == 0,
          "spu block samples match scalar");
    check(spu_diff_state_equal(&fast, &ref),
          "spu block state matches scalar");
    if (trial & 8) {
      check(cd_fast.index == cd_ref.index,
            "spu block CD source consumption matches scalar");
    }
  }
  arena_destroy(arena);
}

static void test_spu_transfer_bulk() {
  Arena* arena = arena_create(8 << 20);
  Spu fast{};
  Spu ref{};
  u8* ram_fast = push_array(arena, u8, SPU_RAM_SIZE);
  u8* ram_ref = push_array(arena, u8, SPU_RAM_SIZE);
  SpuAudioSink sink{};
  spu_init(&fast, ram_fast, &sink);
  spu_init(&ref, ram_ref, &sink);
  for (u32 i = 0; i < SPU_RAM_SIZE; i++) {
    ram_fast[i] = (u8)(i * 31u + 7u);
    ram_ref[i] = ram_fast[i];
  }

  u32 const starts[] = {0u, 2u, 4u, SPU_RAM_SIZE - 4u, SPU_RAM_SIZE - 2u,
                        SPU_RAM_SIZE - 8u, 0x12344u};
  u32 const counts[] = {1u, 3u, 129u};
  u32 values[160];
  for (u32 i = 0; i < countof(values); i++) {
    values[i] = 0x9E3779B9u * (i + 1u);
  }
  for (u32 start : starts) {
    for (u32 count : counts) {
      fast.transfer_current = start;
      ref.transfer_current = start;
      spu_transfer_write_words(&fast, values, count);
      for (u32 i = 0; i < count; i++) {
        spu_transfer_write_word(&ref, values[i]);
      }
      check(fast.transfer_current == ref.transfer_current,
            "spu bulk write cursor matches");
      check(memcmp(ram_fast, ram_ref, SPU_RAM_SIZE) == 0,
            "spu bulk write bytes match");

      u32 read_fast[160];
      u32 read_ref[160];
      fast.transfer_current = start;
      ref.transfer_current = start;
      spu_transfer_read_words(&fast, read_fast, count);
      for (u32 i = 0; i < count; i++) {
        read_ref[i] = spu_transfer_read_word(&ref);
      }
      check(memcmp(read_fast, read_ref, (iz)count * sizeof(u32)) == 0,
            "spu bulk read words match");
      check(fast.transfer_current == ref.transfer_current,
            "spu bulk read cursor matches");
    }
  }

  // Manual-write FIFO drain across the 512 KiB wrap.
  Spu fifo{};
  u8* ram_fifo = push_array(arena, u8, SPU_RAM_SIZE);
  u8* ram_expect = push_array(arena, u8, SPU_RAM_SIZE);
  SpuAudioSink fifo_sink{};
  spu_init(&fifo, ram_fifo, &fifo_sink);
  mem_zero(ram_expect, (iz)SPU_RAM_SIZE);
  spu_write(&fifo, SPU_OFFSET_TSA, (u16)((SPU_RAM_SIZE - 8) / 8), 2);
  for (u32 i = 0; i < 6; i++) {
    u16 half = (u16)(0x1200u + i * 0x33u);
    spu_write(&fifo, SPU_OFFSET_FIFO, half, 2);
    u32 addr = (SPU_RAM_SIZE - 8 + i * 2u) & SPU_RAM_MASK;
    ram_expect[addr] = (u8)(half & 0xFFu);
    ram_expect[(addr + 1u) & SPU_RAM_MASK] = (u8)(half >> 8);
  }
  spu_write(&fifo, SPU_OFFSET_SPUCNT, 0x0050u, 2); // ManualWrite + IRQ
  check(fifo.fifo_count == 0, "spu manual write drains the FIFO");
  check(memcmp(ram_fifo, ram_expect, SPU_RAM_SIZE) == 0,
        "spu FIFO drain wraps the transfer address");
  check(fifo.transfer_current ==
            ((SPU_RAM_SIZE - 8 + 12) & SPU_RAM_MASK),
        "spu FIFO drain advances the transfer cursor");
  check(fifo.irq, "spu FIFO drain latches the transfer IRQ");

  arena_destroy(arena);
}

static void test_cdrom_cdda_render() {
  Arena* arena = arena_create(1 << 20);
  Cdrom base{};
  base.atv[0] = 0x80;
  base.atv[2] = 0x80;
  base.playing = true;
  base.position_lba = 0;
  base.cdda_end_lba = 100;
  base.cdda_frame = 1;
  for (u32 i = 0; i < DISC_SECTOR_SIZE; i++) {
    base.cdda_sector[i] = (u8)(i * 7u + 3u);
  }
  Cdrom frame_player{};
  mem_copy(&frame_player, &base, (iz)sizeof(Cdrom));
  Cdrom bulk_player{};
  mem_copy(&bulk_player, &base, (iz)sizeof(Cdrom));
  s16 bulk[300 * 2];
  cdrom_cdda_render(&bulk_player, bulk, 300);
  bool samples_match = true;
  for (u32 i = 0; i < 300; i++) {
    s16 left = 0;
    s16 right = 0;
    cdrom_cdda_frame(&frame_player, &left, &right);
    samples_match = samples_match && bulk[i * 2] == left &&
                    bulk[i * 2 + 1] == right;
  }
  check(samples_match, "cdda render matches per-frame output");
  check(frame_player.cdda_frame == bulk_player.cdda_frame &&
            frame_player.position_lba == bulk_player.position_lba,
        "cdda render advances sector position identically");

  Cdrom xa_base{};
  xa_base.xa_active = true;
  xa_base.xa_frames = 400;
  xa_base.xa_phase = 0;
  xa_base.xa_step = (u32)((((u64)37800u << 16) + 44100u / 2u) / 44100u);
  xa_base.atv[0] = 0x80;
  xa_base.atv[2] = 0x80;
  for (u32 i = 0; i < CDROM_XA_FRAME_CAPACITY; i++) {
    xa_base.xa_left[i] = (s16)(i * 97u);
    xa_base.xa_right[i] = (s16)(-(s32)(i * 53u));
  }
  Cdrom xa_frame_player{};
  mem_copy(&xa_frame_player, &xa_base, (iz)sizeof(Cdrom));
  Cdrom xa_bulk_player{};
  mem_copy(&xa_bulk_player, &xa_base, (iz)sizeof(Cdrom));
  s16 xa_bulk[300 * 2];
  cdrom_cdda_render(&xa_bulk_player, xa_bulk, 300);
  bool xa_match = true;
  for (u32 i = 0; i < 300; i++) {
    s16 left = 0;
    s16 right = 0;
    cdrom_cdda_frame(&xa_frame_player, &left, &right);
    xa_match = xa_match && xa_bulk[i * 2] == left &&
               xa_bulk[i * 2 + 1] == right;
  }
  check(xa_match, "xa render matches per-frame output");
  check(xa_frame_player.xa_phase == xa_bulk_player.xa_phase &&
            xa_frame_player.xa_active == xa_bulk_player.xa_active,
        "xa render advances phase and active state identically");

  // Ending playback at a sector boundary must take the same path in bulk.
  Cdrom ended{};
  ended.playing = true;
  ended.position_lba = 5;
  ended.cdda_end_lba = 5;
  ended.cdda_frame = 0;
  Cdrom ended_bulk{};
  mem_copy(&ended_bulk, &ended, (iz)sizeof(Cdrom));
  s16 ended_left = 0;
  s16 ended_right = 0;
  cdrom_cdda_frame(&ended, &ended_left, &ended_right);
  s16 ended_buffer[2] = {1, 1};
  cdrom_cdda_render(&ended_bulk, ended_buffer, 1);
  check(ended_left == ended_buffer[0] && ended_right == ended_buffer[1] &&
            ended.playing == ended_bulk.playing,
        "cdda render matches end-of-track transition");
  arena_destroy(arena);
}

static void test_spu_cd_audio() {
  Arena* arena = arena_create(64 << 20);
  CdSink capture{};
  SpuAudioSink sink{
      .push = cd_sink_push,
      .ctx = &capture,
  };
  MachineConfig config{
      .audio_sink = &sink,
  };
  Machine* machine = machine_create(arena, config);

  CdFake fake{0x1000, 0x2000};
  machine->spu.cd_source.frame = cd_fake_frame;
  machine->spu.cd_source.ctx = &fake;
  check(!spu_sample_idle(&machine->spu),
        "active CD source keeps the SPU on exact samples");
  check(spu_next_observable_cycles(&machine->spu) ==
            spu_next_sample_cycles(&machine->spu),
        "active CD source keeps the sample deadline");
  machine->spu.regs[SPU_OFFSET_AVOLL >> 1] = 0x7FFF;
  machine->spu.regs[SPU_OFFSET_AVOLR >> 1] = 0x7FFF;
  machine->spu.control = 0;
  machine->spu.control_enable = 1;
  machine->spu.control_unmute = 1;
  machine->spu.control_i2sa_input = 1;

  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  spu_flush(&machine->spu);
  check(capture.count == 1 && capture.frames[0][0] == 0x0FFF &&
            capture.frames[0][1] == 0x1FFF,
        "cd audio is mixed");

  machine->spu.control = 0; // voices disabled, CD still on
  machine->spu.control_i2sa_input = 1;
  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  spu_flush(&machine->spu);
  check(capture.count == 2 && capture.frames[1][0] == 0x0FFF,
        "cd audio bypasses the spu enable and mute bits");

  machine->spu.control = 0; // gate off
  machine->spu.control_enable = 1;
  machine->spu.control_unmute = 1;
  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  spu_flush(&machine->spu);
  check(capture.count == 3 && capture.frames[2][0] == 0,
        "cd input enable gates audio");

  machine->spu.control = 0;
  machine->spu.control_enable = 1;
  machine->spu.control_unmute = 1;
  machine->spu.control_i2sa_input = 1;
  machine->spu.regs[SPU_OFFSET_AVOLL >> 1] = 0x4000;
  machine->spu.regs[SPU_OFFSET_AVOLR >> 1] = 0x4000;
  spu_step(&machine->spu, SPU_SAMPLE_CYCLES);
  spu_flush(&machine->spu);
  check(capture.count == 4 && capture.frames[3][0] == 0x0800 &&
            capture.frames[3][1] == 0x1000,
        "cd volume scales the input");

  arena_destroy(arena);
}

static void test_file_map() {
  // Map a small temporary file read-only and release it.
  char const* path = "slopstation_file_map_test.tmp";
  u8 const content[5] = {1, 2, 3, 4, 5};
  std::FILE* file = std::fopen(path, "wb");
  check(file != nullptr, "file_map temp create");
  check(std::fwrite(content, 1, sizeof(content), file) == sizeof(content),
        "file_map temp write");
  std::fclose(file);

  FileMap map{};
  check(file_map(str_from_cstr(path), &map), "file_map maps");
  check(map.size == sizeof(content), "file_map size");
  check(std::memcmp(map.data, content, sizeof(content)) == 0,
        "file_map contents");
  file_unmap(&map);
  check(map.data == nullptr && map.size == 0, "file_unmap clears");
  check(std::remove(path) == 0, "file_map temp remove");
  check(!file_map("slopstation_missing_file.tmp", &map),
        "file_map rejects missing");
}

static void test_sio0_registers() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  bus_write16(&machine->bus, 0x1F801048, 0x000D);
  check(bus_read16(&machine->bus, 0x1F801048) == 0x000D,
        "sio0 mode round trip");

  bus_write16(&machine->bus, 0x1F80104A, 0x1003);
  check(bus_read16(&machine->bus, 0x1F80104A) == 0x1003,
        "sio0 ctrl round trip");

  bus_write16(&machine->bus, 0x1F80104E, 0x0088);
  check(bus_read16(&machine->bus, 0x1F80104E) == 0x0088,
        "sio0 baud round trip");

  // A byte store to DR is one data byte and starts a transfer.
  bus_write8(&machine->bus, 0x1F801040, 0x42);
  check(machine->sio0.rx_pending, "sio0 byte starts a transfer");
  check(machine->sio0.rx == 0xFF, "sio0 byte reaches the engine");
  check((bus_read16(&machine->bus, 0x1F801044) & SIO0_STAT_TX_READY) != 0,
        "sio0 reports tx ready");

  // CTRL.6 restores the power-on register values and aborts the transfer.
  bus_write16(&machine->bus, 0x1F80104A, 0x0040);
  check(bus_read16(&machine->bus, 0x1F801048) == 0, "sio0 mode reset");
  check(bus_read16(&machine->bus, 0x1F80104A) == 0, "sio0 ctrl reset");
  check(bus_read16(&machine->bus, 0x1F80104E) == 0, "sio0 baud reset");
  check(!machine->sio0.rx_pending, "sio0 reset aborts the transfer");

  // A DR write without TXEN must not start an exchange.
  bus_write8(&machine->bus, 0x1F801040, 0x01);
  check(!machine->sio0.rx_pending, "sio0 needs txen to transfer");
  bus_write16(&machine->bus, 0x1F80104A, 0x0001);
  bus_write8(&machine->bus, 0x1F801040, 0x01);
  check(machine->sio0.rx_pending && machine->sio0.rx == 0xFF,
        "sio0 transfers with txen");

  // The controller request follows the transfer window, not the byte.
  check(!machine->sio0.irq, "sio0 request is deferred");
  sio0_step(&machine->sio0, 1000);
  check(!machine->sio0.irq, "sio0 request waits for the window");
  sio0_step(&machine->sio0, 600);
  check(machine->sio0.irq, "sio0 request arrives after the window");
  bus_write16(&machine->bus, 0x1F80104A, 0x0010);
  check(!machine->sio0.irq, "ctrl.4 clears the sio0 request");

  // Port 2 is independently populated: an empty slot times out, a card
  // answers its address byte.
  bus_write16(&machine->bus, 0x1F80104A, 0x2001);
  machine->sio0.port[1].card.data = nullptr;
  bus_write8(&machine->bus, 0x1F801040, 0x81);
  check(!machine->sio0.ack && machine->sio0.rx == 0xFF,
        "empty port 2 times out");
  machine->sio0.port[1].card.data = machine->sio0.port[0].card.data;
  machine->sio0.port[1].card.flag = 0x08;
  bus_write8(&machine->bus, 0x1F801040, 0x81);
  check(machine->sio0.ack, "port 2 card acknowledges its address");

  arena_destroy(arena);
}

static void test_memory_card_image() {
  char path[512];
  char const* temp = std::getenv("TEMP");
  std::snprintf(path, sizeof(path), "%s/slopstation_card_image_test.mcd",
                temp ? temp : ".");
  std::remove(path);

  Arena* arena = arena_create(64 << 20);
  MachineConfig config{
      .card_path = {str_from_cstr(path)},
  };
  Machine* first = machine_create(arena, config);
  u8* card = first->sio0.port[0].card.data;
  check(card != nullptr, "card port 1 is populated");
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    card[5 * MEMORY_CARD_SECTOR_SIZE + i] = (u8)(i ^ 0x5Au);
  }
  machine_save_cards(first);
  check(file_exists(config.card_path[0]), "card image is written");

  Arena* arena2 = arena_create(64 << 20);
  Machine* second = machine_create(arena2, config);
  check(second->sio0.port[0].card.data[5 * MEMORY_CARD_SECTOR_SIZE] == 0x5Au,
        "card image is loaded");
  arena_destroy(arena2);
  arena_destroy(arena);
  std::remove(path);
}

static void test_memory_card_format() {
  Arena* arena = arena_create(1 << 20);
  u8* data = push_array(arena, u8, MEMORY_CARD_SIZE);
  memory_card_format(data);

  check(data[0] == 'M' && data[1] == 'C', "card header");
  check(data[MEMORY_CARD_SECTOR_SIZE - 1] == 0x0E, "empty card checksum");
  check(data[MEMORY_CARD_SECTOR_SIZE - 1] == memory_card_frame_checksum(data),
        "header checksum");

  for (u32 i = 1; i < 16; i++) {
    u8* frame = data + (iz)i * MEMORY_CARD_SECTOR_SIZE;
    check(frame[0] == 0xA0, "free directory state");
    check(frame[MEMORY_CARD_SECTOR_SIZE - 1] ==
              memory_card_frame_checksum(frame),
          "directory checksum");
  }
  for (u32 i = 16; i < 36; i++) {
    u8* frame = data + (iz)i * MEMORY_CARD_SECTOR_SIZE;
    check(frame[0] == 0xFF && frame[3] == 0xFF, "empty broken-sector entry");
    check(frame[MEMORY_CARD_SECTOR_SIZE - 1] ==
              memory_card_frame_checksum(frame),
          "broken-sector checksum");
  }

  arena_destroy(arena);
}

static void card_write_packet(MemoryCard* card, u16 address, u8 const* data,
                              u8 checksum) {
  memory_card_receive(card, MEMORY_CARD_ADDRESS);
  memory_card_receive(card, 'W');
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  memory_card_receive(card, (u8)(address >> 8));
  memory_card_receive(card, (u8)address);
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    memory_card_receive(card, data[i]);
  }
  memory_card_receive(card, checksum);
}

static void card_read_packet(MemoryCard* card, u16 address, u8* out) {
  memory_card_receive(card, MEMORY_CARD_ADDRESS);
  memory_card_receive(card, 'R');
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  memory_card_receive(card, (u8)(address >> 8));
  memory_card_receive(card, (u8)address);
  // Acknowledge 1, acknowledge 2, confirmed address MSB/LSB.
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    out[i] = card->tx;
    memory_card_receive(card, 0x00);
  }
  check(card->tx == card->checksum, "read checksum");
  memory_card_receive(card, 0x00);
  check(card->tx == 0x47, "read end byte");
  memory_card_receive(card, 0x00);
  check(!card->ack, "read ends without ack");
}

static void test_memory_card_protocol() {
  Arena* arena = arena_create(1 << 20);
  MemoryCard card{};
  card.data = push_array(arena, u8, MEMORY_CARD_SIZE);
  card.flag = 0x08;
  memory_card_format(card.data);
  memory_card_reset_protocol(&card);

  // Address selection reports the flag and requests the command byte.
  check(memory_card_receive(&card, MEMORY_CARD_ADDRESS), "card address");
  check(card.tx == 0x08, "flag before write");
  check(card.ack, "card acks the address");

  // Get ID.
  memory_card_receive(&card, 'S');
  u8 const id_replies[8] = {0x5A, 0x5D, 0x5C, 0x5D, 0x04, 0x00, 0x00, 0x80};
  for (u32 i = 0; i < 8; i++) {
    check(card.tx == id_replies[i], "id reply");
    memory_card_receive(&card, 0x00);
  }
  check(!card.ack, "id ends without ack");

  // Write sector 1 and verify the image changed.
  u8 sector[MEMORY_CARD_SECTOR_SIZE];
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    sector[i] = (u8)i;
  }
  u16 const address = 1;
  u8 checksum = (u8)(address >> 8) ^ (u8)address;
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    checksum ^= sector[i];
  }

  memory_card_reset_protocol(&card);
  card_write_packet(&card, address, sector, checksum);
  check(card.tx == 0x5C, "write acknowledge 1");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x5D, "write acknowledge 2");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x47, "write good end byte");
  memory_card_receive(&card, 0x00);
  check(!card.ack, "write ends without ack");
  check(std::memcmp(card.data + (iz)address * MEMORY_CARD_SECTOR_SIZE, sector,
                    MEMORY_CARD_SECTOR_SIZE) == 0,
        "write stored the sector");
  check(card.flag == 0x00, "flag clears after a write");

  // Read it back.
  u8 readback[MEMORY_CARD_SECTOR_SIZE] = {};
  memory_card_reset_protocol(&card);
  card_read_packet(&card, address, readback);
  check(std::memcmp(readback, sector, MEMORY_CARD_SECTOR_SIZE) == 0,
        "read returned the written sector");

  // A bad checksum leaves the sector unchanged.
  u8 before[MEMORY_CARD_SECTOR_SIZE];
  mem_copy(before, card.data + (iz)address * MEMORY_CARD_SECTOR_SIZE,
           MEMORY_CARD_SECTOR_SIZE);
  u8 bad_sector[MEMORY_CARD_SECTOR_SIZE];
  mem_copy(bad_sector, sector, MEMORY_CARD_SECTOR_SIZE);
  bad_sector[0] ^= 0xFF;

  memory_card_reset_protocol(&card);
  card_write_packet(&card, address, bad_sector, checksum);
  memory_card_receive(&card, 0x00);
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x4E, "bad checksum end byte");
  check(std::memcmp(card.data + (iz)address * MEMORY_CARD_SECTOR_SIZE, before,
                    MEMORY_CARD_SECTOR_SIZE) == 0,
        "bad checksum leaves the sector unchanged");

  // An out-of-range sector reports FFFFh and aborts.
  memory_card_reset_protocol(&card);
  memory_card_receive(&card, MEMORY_CARD_ADDRESS);
  memory_card_receive(&card, 'R');
  memory_card_receive(&card, 0x00);
  memory_card_receive(&card, 0x00);
  memory_card_receive(&card, 0x04);
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x5C, "invalid sector acknowledge 1");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x5D, "invalid sector acknowledge 2");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0xFF, "invalid confirmed address MSB");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0xFF, "invalid confirmed address LSB");
  memory_card_receive(&card, 0x00);
  check(!card.ack, "invalid sector aborts");

  // A packet reset clears protocol state but keeps the card image.
  memory_card_reset_protocol(&card);
  check(std::memcmp(card.data + (iz)address * MEMORY_CARD_SECTOR_SIZE, sector,
                    MEMORY_CARD_SECTOR_SIZE) == 0,
        "protocol reset preserves the card image");

  arena_destroy(arena);
}

static void test_trace_dev() {
  char const* path = "slopstation_trace_dev_test.txt";
  TraceDev trace{};
  check(trace_dev_open(&trace, path, 7), "trace opens");

  // Only the selected field is recorded.
  trace_dev_access(&trace, 6, 100, 0x80001000, "cd", 1, false, 0x22);
  check(trace.lines == 0, "trace ignores other fields");
  trace_dev_access(&trace, 7, 101, 0x80001000, "cd", 1, false, 0x22);
  trace_dev_access(&trace, 7, 102, 0x80001004, "irq", 0, true, 0x4);
  check(trace.lines == 2, "trace counts device accesses");

  u32 const hot_pc = 0x80002000;
  for (u32 i = 0; i < 70; i++) {
    trace_dev_sample(&trace, 7, hot_pc);
  }
  trace_dev_sample(&trace, 7, 0x80003000);
  check(trace.samples == 71, "trace counts samples");
  check(trace.pc_entries == 2, "trace tracks distinct PCs");

  // The access log stops at the cap but the PC samples continue.
  trace.lines = TRACE_DEV_MAX_LINES;
  trace_dev_access(&trace, 7, 103, 0x80001000, "spu", 0, true, 0);
  check(trace.cap_hit && trace.lines == TRACE_DEV_MAX_LINES,
        "trace caps access lines");
  trace_dev_sample(&trace, 7, 0x80004000);
  check(trace.samples == 72, "samples continue after the cap");

  trace_dev_field_end(&trace);
  check(trace.finished, "trace field ends once");

  FILE* file = std::fopen(path, "r");
  check(file != nullptr, "trace file readable");
  char line[256] = {};
  bool saw_top = false;
  bool saw_hot = false;
  bool saw_last = false;
  while (std::fgets(line, (int)sizeof(line), file)) {
    if (std::strstr(line, "# top-pcs")) {
      saw_top = true;
    }
    if (std::strstr(line, "# last-pcs")) {
      saw_last = true;
    }
    if (std::strstr(line, "80002000 70")) {
      saw_hot = true;
    }
  }
  std::fclose(file);
  check(saw_top && saw_last && saw_hot, "trace dumps top and last PCs");
  trace_dev_close(&trace);
  std::remove(path);
}

static void test_rsp_codec() {
  check(rsp_checksum("abc", 3) == 0x26, "rsp checksum");
  check(rsp_checksum("", 0) == 0, "rsp empty checksum");

  char encoded[RSP_ENCODED_MAX] = {};
  iz encoded_len = rsp_encode_packet(encoded, (iz)sizeof(encoded), "abc", 3);
  check(encoded_len == 7, "rsp encoded length");
  check(std::memcmp(encoded, "$abc#26", 7) == 0, "rsp encoded bytes");

  char decoded[RSP_PACKET_MAX] = {};
  iz decoded_len = 0;
  check(rsp_decode_packet(encoded, encoded_len, decoded, (iz)sizeof(decoded),
                          &decoded_len),
        "rsp decode");
  check(decoded_len == 3 && std::memcmp(decoded, "abc", 3) == 0,
        "rsp decode payload");

  encoded[6] = '0';
  check(!rsp_decode_packet(encoded, encoded_len, decoded, (iz)sizeof(decoded),
                           &decoded_len),
        "rsp bad checksum rejected");

  u8 raw[] = {0x00, 0x7F, 0xAB, 0xFF};
  char hex[16] = {};
  iz hex_len = rsp_hex_encode(hex, (iz)sizeof(hex), raw, (iz)sizeof(raw));
  check(hex_len == 8 && std::memcmp(hex, "007fabff", 8) == 0, "rsp hex encode");
  u8 roundtrip[8] = {};
  iz roundtrip_len = 0;
  check(rsp_hex_decode(hex, hex_len, roundtrip, (iz)sizeof(roundtrip),
                       &roundtrip_len),
        "rsp hex decode");
  check(roundtrip_len == 4 && std::memcmp(raw, roundtrip, 4) == 0,
        "rsp hex roundtrip");

  char escaped[] = {'a', '}', 'b', 'c'};
  iz unescaped = rsp_unescape(escaped, 4);
  check(unescaped == 3 && escaped[0] == 'a' && escaped[1] == 'B' &&
            escaped[2] == 'c',
        "rsp binary unescape");

  char chunk[16] = {};
  iz chunk_len = rsp_xfer_chunk(chunk, (iz)sizeof(chunk), "abcdef", 6, 0, 3);
  check(chunk_len == 4 && chunk[0] == 'm' &&
            std::memcmp(chunk + 1, "abc", 3) == 0,
        "rsp xfer more chunk");
  chunk_len = rsp_xfer_chunk(chunk, (iz)sizeof(chunk), "abcdef", 6, 3, 3);
  check(chunk_len == 4 && chunk[0] == 'l' &&
            std::memcmp(chunk + 1, "def", 3) == 0,
        "rsp xfer last chunk");
  chunk_len = rsp_xfer_chunk(chunk, (iz)sizeof(chunk), "abcdef", 6, 6, 3);
  check(chunk_len == 1 && chunk[0] == 'l', "rsp xfer empty chunk");

  RspCodec codec = {};
  check(rsp_ack_required(&codec), "rsp ack mode default");
  rsp_set_no_ack(&codec, true);
  check(!rsp_ack_required(&codec), "rsp no-ack mode");
}

static void test_sockets() {
  check(os_socket_init(), "socket init");
  u16 port = 0;
  OsSocket listener = os_socket_listen("127.0.0.1", 0, &port);
  check(listener != OS_SOCKET_INVALID, "socket listen");
  check(port != 0, "socket ephemeral port");
  OsSocket client = os_socket_connect("127.0.0.1", port);
  check(client != OS_SOCKET_INVALID, "socket connect");
  OsSocket accepted = os_socket_accept(listener, 1000);
  check(accepted != OS_SOCKET_INVALID, "socket accept");
  check(os_socket_send(client, "hi", 2) == 2, "socket send");
  check(os_socket_wait_readable(accepted, 1000), "socket readable");
  char data[4] = {};
  check(os_socket_recv(accepted, data, 2) == 2 &&
            std::memcmp(data, "hi", 2) == 0,
        "socket recv");
  os_socket_close(accepted);
  os_socket_close(client);
  os_socket_close(listener);
}

static void test_mips_disasm() {
  char text[96] = {};
  mips_disasm_word(0x80010000, 0x00000000, text, (iz)sizeof(text));
  check(str_compare(str_from_cstr(text), "nop") == 0, "disasm nop");
  mips_disasm_word(0x80010000, 0x27BDFFE0, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "addiu") &&
            str_contains(str_from_cstr(text), "$sp"),
        "disasm addiu");
  mips_disasm_word(0x80010000, 0x8C820000, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "lw") &&
            str_contains(str_from_cstr(text), "$v0"),
        "disasm lw");
  mips_disasm_word(0x80010000, 0x00851021, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "addu"), "disasm addu");
  mips_disasm_word(0x80010000, 0x03E00008, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "jr") &&
            str_contains(str_from_cstr(text), "$ra"),
        "disasm jr");
  mips_disasm_word(0x80010000, 0x08004000, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "j 0x80010000"), "disasm j");
  mips_disasm_word(0x80010000, 0x11000002, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "beq") &&
            str_contains(str_from_cstr(text), "0x8001000C"),
        "disasm beq target");
  mips_disasm_word(0x80010000, 0x24040005, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "li") &&
            str_contains(str_from_cstr(text), "$a0"),
        "disasm li");
  mips_disasm_word(0x80010000, 0x012A4021, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "addu"), "disasm addu registers");
  mips_disasm_word(0x80010000, 0xFFFFFFFF, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), ".word"), "disasm unknown");
}

static void test_agent_protocol() {
  char line[] = "fields spu.voice[3].pitch_reg --depth 2";
  char* tokens[16] = {};
  u32 count = agent_tokenize(line, tokens, 16);
  check(count == 4, "agent token count");
  check(str_compare(str_from_cstr(tokens[0]), "fields") == 0,
        "agent token command");
  check(str_compare(str_from_cstr(tokens[1]), "spu.voice[3].pitch_reg") == 0,
        "agent token path");

  char quoted[] = "screenshot --file \"C:\\shots\\a b.png\"";
  char* quoted_tokens[8] = {};
  count = agent_tokenize(quoted, quoted_tokens, 8);
  check(count == 3, "agent quoted token count");
  check(str_compare(str_from_cstr(quoted_tokens[2]), "C:\\shots\\a b.png") == 0,
        "agent quoted token value");

  char json[512] = {};
  iz len = agent_json_string(json, (iz)sizeof(json), "C:\\shots\\a \"b\".png");
  check(len > 0, "agent json string length");
  check(str_contains(str_from_cstr(json), "C:\\\\shots\\\\a \\\"b\\\".png"),
        "agent json string escapes");
  check(str_compare(str_from_cstr(json),
                    "\"C:\\\\shots\\\\a \\\"b\\\".png\"") == 0,
        "agent json string quoted");

  len = agent_ok_json(json, (iz)sizeof(json));
  check(str_contains({json, len}, "\"ok\":true") &&
            str_contains({json, len}, "\"proto\":1"),
        "agent ok envelope");

  len = agent_error_json(json, (iz)sizeof(json), "bad_request",
                         "missing address", "use read ADDR");
  check(str_contains({json, len}, "\"ok\":false") &&
            str_contains({json, len}, "\"code\":\"bad_request\"") &&
            str_contains({json, len}, "\"hint\":\"use read ADDR\""),
        "agent error envelope");

  char help[4096] = {};
  len = agent_help_json(help, (iz)sizeof(help));
  check(len > 0 && str_contains({help, len}, "\"name\":\"state\"") &&
            str_contains({help, len}, "\"usage\":\"run-to ADDR") &&
            str_contains({help, len},
                         "\"example\":\"screenshot --file shot.png\""),
        "agent help table");

  len = agent_schema_json(help, (iz)sizeof(help));
  check(len > 0 && str_contains({help, len}, "\"stop_reasons\"") &&
            str_contains({help, len}, "\"frame_limit\"") &&
            str_contains({help, len}, "\"error_codes\"") &&
            str_contains({help, len}, "\"inline_read\":4096"),
        "agent schema contract");
}

static void test_debug_server_layout() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugServerConfig config{};
  DebugServer* server = debug_server_create(arena, machine, config);

  check(debug_server_register_count() == 104, "debug register count");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 0)),
                    "r0") == 0,
        "register r0");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 31)),
                    "r31") == 0,
        "register r31");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 32)),
                    "lo") == 0,
        "register lo");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 33)),
                    "hi") == 0,
        "register hi");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 34)),
                    "pc") == 0,
        "register pc");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 35)),
                    "sr") == 0,
        "register sr");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 39)),
                    "prid") == 0,
        "register prid");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 40)),
                    "gte_data0") == 0,
        "register gte data");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 72)),
                    "gte_ctrl0") == 0,
        "register gte ctrl");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 103)),
                    "gte_ctrl31") == 0,
        "register gte ctrl last");
  check(debug_server_register_name(server, 104) == nullptr,
        "register index bound");

  check(debug_server_register_offset(0) == 0, "register offset 0");
  check(debug_server_register_offset(34) == 34 * 4, "register pc offset");
  check(debug_server_register_offset(103) == 103 * 4, "register last offset");
  check(debug_server_register_offset(104) == 0xFFFFFFFFu,
        "register offset bound");

  u32 xml_len = 0;
  char const* xml = debug_server_target_xml(server, &xml_len);
  check(xml && xml_len > 0, "target xml present");
  Str xml_text{xml, (iz)xml_len};
  check(str_contains(xml_text, "<architecture>mips</architecture>"),
        "target xml architecture");
  check(str_contains(xml_text, "org.gnu.gdb.mips.cpu"),
        "target xml cpu feature");
  check(str_contains(xml_text, "slopstation.cop0"), "target xml cop0 feature");
  check(str_contains(xml_text, "slopstation.gte"), "target xml gte feature");
  check(str_contains(xml_text,
                     "reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\" "
                     "regnum=\"34\" generic=\"pc\""),
        "target xml pc generic");
  check(str_contains(xml_text, "reg name=\"r29\" bitsize=\"32\" "
                               "type=\"uint32\" regnum=\"29\" generic=\"sp\""),
        "target xml sp generic");

  char chunk[128] = {};
  iz chunk_len =
      rsp_xfer_chunk(chunk, (iz)sizeof(chunk), xml, (iz)xml_len, 0, 64);
  check(chunk_len > 1 && chunk[0] == 'm', "target xml first chunk");
  chunk_len = rsp_xfer_chunk(chunk, (iz)sizeof(chunk), xml, (iz)xml_len,
                             xml_len - 16, 64);
  check(chunk_len > 1 && chunk[0] == 'l', "target xml last chunk");

  arena_destroy(arena);
}

static void test_debug_state_regions() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  check(debug_state_region_count() == 20, "debug region count");
  bool seen[(u32)DebugSubsystem::Count] = {};
  u32 state_regions = 0;
  u32 buffer_regions = 0;

  for (u32 i = 0; i < debug_state_region_count(); i++) {
    DebugRegionInfo const& region = debug_state_region(i);
    check(region.name && region.name[0] != 0, "debug region name");
    check(region.size > 0, "debug region size");
    check((u64)region.base + region.size <= 0x100000000ull,
          "debug region range");

    for (u32 j = 0; j < i; j++) {
      DebugRegionInfo const& other = debug_state_region(j);
      bool disjoint = (u64)region.base + region.size <= other.base ||
                      (u64)other.base + other.size <= region.base;
      check(disjoint, "debug regions do not overlap");
    }

    DebugRegionInfo const* found = nullptr;
    u32 offset = 0;
    check(debug_state_region_lookup(region.base, &found, &offset),
          "region base lookup");
    check(found == &region && offset == 0, "region base identity");
    check(debug_state_region_lookup(region.base + region.size - 1, &found,
                                    &offset),
          "region last byte lookup");
    check(found == &region && offset == region.size - 1,
          "region last byte identity");

    if (region.is_buffer) {
      buffer_regions++;
    } else {
      check((u32)region.subsystem < (u32)DebugSubsystem::Count,
            "state region has a subsystem");
      check(!seen[(u32)region.subsystem], "state region is unique");
      seen[(u32)region.subsystem] = true;
      state_regions++;
      DebugStructDesc const* desc =
          debug_state_struct_for_subsystem(region.subsystem);
      check(desc != nullptr, "state region has a descriptor");
      check(desc->size == region.size, "descriptor and region sizes agree");
      check(desc->size <= 0x10000, "state region fits its block");
    }
  }

  check(state_regions == (u32)DebugSubsystem::Count,
        "every subsystem has a region");
  check(buffer_regions == 6, "six buffer regions");
  for (u32 i = 0; i < (u32)DebugSubsystem::Count; i++) {
    check(seen[i], "subsystem region present");
  }

  u32 first_word = 0;
  check(debug_state_read(state, DebugSubsystem::Gpu, 0, 4, &first_word),
        "region table supports state reads");
  u8 gpu_base[4] = {};
  check(debug_state_read_address(state, 0xE0030000u, 4, gpu_base),
        "gpu state base address read");

  arena_destroy(arena);
}

static void test_debug_state_mirrors() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->cpu.gpr[4] = 0xDEADBEEF;
  machine->cpu.pending_load.reg = 7;
  machine->cpu.pending_load.value = 0x12345678;
  machine->bus.ram_mirror_size = 0x200000;
  machine->bus.bios_mirror_enabled = true;
  machine->cache.block_count = 77;
  machine->cache.enabled = true;
  machine->device_cycles = 99;
  machine->device_hblank_ticks = 3;
  machine->io_regs[96] = 0x5A;
  machine->gpu.status = 0x14802000;
  machine->gpu.draw_area_left = -5;
  machine->gpu.gp0_params[2] = 0x12345678;
  machine->timers.channel[0].counter = 0x1234;
  machine->timers.channel[0].mode = 0x0045;
  machine->dma.channel[2].madr = 0x1F801000;
  machine->dma.control = 0x07654321;
  machine->interrupts.status = 0x00000401;
  machine->spu.regs[4] = 0xABCD;
  machine->spu.voice[3].pitch_reg = 0x1234;
  machine->spu.voice[3].sweep_left.step = -3;
  machine->spu.control = 0xC000;
  machine->cdrom.bank = 2;
  machine->cdrom.pending[0].cause = 5;
  machine->cdrom.param[3] = 0x77;
  machine->mdec.quant_y[5] = 0x4321;
  machine->mdec.depth = 2;
  machine->sio0.mode = 0x1234;
  machine->sio0.port[0].pad.state.buttons = 0xFFFE;
  machine->sio0.port[0].card.flag = 0x08;
  machine->sio0.port[0].card.buffer[3] = 0x5A;
  machine->cdrom.disc.track_count = 2;
  machine->cdrom.disc.tracks[1].start_lba = 0x1234;
  machine->cdrom.disc.tracks[1].mode = DiscTrackMode::Mode2;
  machine->cdrom.disc.title[0] = 'X';
  machine->cpu.gte.v[1].x = 0x1234;
  machine->cpu.gte.rgb[2].g = 0xAB;
  machine->cpu.gte.flag = 0x40000000;
  debug_state_invalidate(state);

  DebugFieldView view = {};

  check(debug_state_get(state, "cpu.gpr[4]", &view), "cpu gpr path");
  check(view.data && *(u32 const*)view.data == 0xDEADBEEF, "cpu gpr value");
  check(debug_state_get(state, "cpu.pending_load.reg", &view),
        "pending load path");
  check(view.data && *(u32 const*)view.data == 7, "pending load value");

  check(debug_state_get(state, "bus.ram_mirror_size", &view),
        "bus mirror path");
  check(view.data && *(u32 const*)view.data == 0x200000, "bus mirror value");
  check(debug_state_get(state, "bus.bios_mirror_enabled", &view),
        "bus bios mirror path");
  check(view.data && *(bool const*)view.data, "bus bios mirror value");

  check(debug_state_get(state, "cache.block_count", &view), "cache count path");
  check(view.data && *(u32 const*)view.data == 77, "cache count value");
  check(debug_state_get(state, "cache.enabled", &view), "cache enabled path");
  check(view.data && *(bool const*)view.data, "cache enabled value");

  check(debug_state_get(state, "machine.device_cycles", &view),
        "machine cycles path");
  check(view.data && *(u32 const*)view.data == 99, "machine cycles value");
  check(debug_state_get(state, "machine.io_regs[96]", &view),
        "machine io path");
  check(view.data && *view.data == 0x5A, "machine io value");

  check(debug_state_get(state, "gpu.status", &view), "gpu status path");
  check(view.data && *(u32 const*)view.data == 0x14802000, "gpu status value");
  check(debug_state_get(state, "gpu.draw_area_left", &view), "gpu draw path");
  check(view.data && *(s32 const*)view.data == -5, "gpu draw value");
  check(debug_state_get(state, "gpu.gp0_params[2]", &view), "gpu param path");
  check(view.data && *(u32 const*)view.data == 0x12345678, "gpu param value");

  check(debug_state_get(state, "timers.channel[0].counter", &view),
        "timer counter path");
  check(view.data && *(u16 const*)view.data == 0x1234, "timer counter value");
  check(debug_state_get(state, "timers.channel[0].mode", &view),
        "timer mode path");
  check(view.data && *(u16 const*)view.data == 0x0045, "timer mode value");

  check(debug_state_get(state, "dma.channel[2].madr", &view),
        "dma channel path");
  check(view.data && *(u32 const*)view.data == 0x1F801000, "dma channel value");
  check(debug_state_get(state, "dma.control", &view), "dma control path");
  check(view.data && *(u32 const*)view.data == 0x07654321, "dma control value");
  check(debug_state_get(state, "interrupts.status", &view), "interrupt path");
  check(view.data && *(u32 const*)view.data == 0x00000401, "interrupt value");

  check(debug_state_get(state, "spu.regs[4]", &view), "spu regs path");
  check(view.data && *(u16 const*)view.data == 0xABCD, "spu regs value");
  check(debug_state_get(state, "spu.voice[3].pitch_reg", &view),
        "spu voice path");
  check(view.data && *(u16 const*)view.data == 0x1234, "spu voice value");
  check(debug_state_get(state, "spu.voice[3].sweep_left.step", &view),
        "spu sweep path");
  check(view.data && *(s32 const*)view.data == -3, "spu sweep value");
  check(debug_state_get(state, "spu.control", &view), "spu control path");
  check(view.data && *(u16 const*)view.data == 0xC000, "spu control value");

  check(debug_state_get(state, "cdrom.bank", &view), "cdrom bank path");
  check(view.data && *view.data == 2, "cdrom bank value");
  check(debug_state_get(state, "cdrom.pending[0].cause", &view),
        "cdrom pending path");
  check(view.data && *view.data == 5, "cdrom pending value");
  check(debug_state_get(state, "cdrom.param[3]", &view), "cdrom param path");
  check(view.data && *view.data == 0x77, "cdrom param value");

  check(debug_state_get(state, "mdec.quant_y[5]", &view), "mdec quant path");
  check(view.data && *(u16 const*)view.data == 0x4321, "mdec quant value");
  check(debug_state_get(state, "mdec.depth", &view), "mdec depth path");
  check(view.data && *view.data == 2, "mdec depth value");

  check(debug_state_get(state, "sio0.mode", &view), "sio0 mode path");
  check(view.data && *(u16 const*)view.data == 0x1234, "sio0 mode value");
  check(debug_state_get(state, "sio0.port[0].pad.state.buttons", &view),
        "pad path");
  check(view.data && *(u16 const*)view.data == 0xFFFE, "pad value");
  check(debug_state_get(state, "sio0.port[0].card.flag", &view),
        "card flag path");
  check(view.data && *view.data == 0x08, "card flag value");
  check(debug_state_get(state, "sio0.port[0].card.buffer[3]", &view),
        "card buffer path");
  check(view.data && *view.data == 0x5A, "card buffer value");

  check(debug_state_get(state, "disc.track_count", &view),
        "disc track count path");
  check(view.data && *(iz const*)view.data == 2, "disc track count value");
  check(debug_state_get(state, "disc.tracks[1].start_lba", &view),
        "disc track path");
  check(view.data && *(u32 const*)view.data == 0x1234, "disc track value");
  check(debug_state_get(state, "disc.tracks[1].mode", &view), "disc mode path");
  check(view.data && *view.data == (u8)DiscTrackMode::Mode2, "disc mode value");
  check(debug_state_get(state, "disc.title[0]", &view), "disc title path");
  check(view.data && *(char const*)view.data == 'X', "disc title value");

  check(debug_state_get(state, "gte.v[1].x", &view), "gte vertex path");
  check(view.data && *(s16 const*)view.data == 0x1234, "gte vertex value");
  check(debug_state_get(state, "gte.rgb[2].c[1]", &view), "gte rgb path");
  check(view.data && *view.data == 0xAB, "gte rgb value");
  check(debug_state_get(state, "gte.flag", &view), "gte flag path");
  check(view.data && *(u32 const*)view.data == 0x40000000, "gte flag value");

  u64 pointer_value = ~(u64)0;
  check(debug_state_read(state, DebugSubsystem::Bus, offsetof(Bus, ram),
                         (u32)sizeof(void*), &pointer_value),
        "bus pointer read");
  check(pointer_value == 0, "bus pointer excluded");
  u64 child_value = ~(u64)0;
  check(debug_state_read(state, DebugSubsystem::Cpu, offsetof(Cpu, gte),
                         (u32)sizeof(u64), &child_value),
        "cpu child read");
  check(child_value == 0, "cpu child view excluded from parent mirror");

  arena_destroy(arena);
}

static void test_debug_state_buffers() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->gpu.vram[0] = 0x1234;
  machine->spu.ram[0] = 0x56;
  machine->sio0.port[0].card.data[0] = 0xAB;
  machine->mdec.input[0] = 0x11223344;
  machine->mdec.output[0] = 0x77;

  u16 pixel = 0;
  check(debug_state_read_address(state, 0xF0000000u, 2, &pixel), "vram read");
  check(pixel == 0x1234, "vram value");
  u8 sample = 0;
  check(debug_state_read_address(state, 0xF1000000u, 1, &sample),
        "spu ram read");
  check(sample == 0x56, "spu ram value");
  u8 card = 0;
  check(debug_state_read_address(state, 0xF2000000u, 1, &card), "card0 read");
  check(card == 0xAB, "card0 value");
  check(debug_state_read_address(state, 0xF2020000u, 1, &card), "card1 read");
  check(card == 0, "card1 empty slot reads zero");
  u32 mdec = 0;
  check(debug_state_read_address(state, 0xF3000000u, 4, &mdec),
        "mdec input read");
  check(mdec == 0x11223344, "mdec input value");
  check(debug_state_read_address(state, 0xF4000000u, 1, &sample),
        "mdec output read");
  check(sample == 0x77, "mdec output value");

  u32 expected_sizes[] = {0x100000, 0x80000, 0x20000,
                          0x20000,  0x40000, 0x100000};
  u32 buffer_size_index = 0;
  for (u32 i = 0; i < debug_state_region_count(); i++) {
    DebugRegionInfo const& region = debug_state_region(i);
    if (!region.is_buffer) {
      continue;
    }
    check(buffer_size_index < (u32)countof(expected_sizes),
          "buffer size index");
    check(region.size == expected_sizes[buffer_size_index],
          "buffer region size");
    buffer_size_index++;
  }
  check(buffer_size_index == (u32)countof(expected_sizes),
        "all buffer sizes checked");

  u8 too_large[8] = {};
  check(!debug_state_read_address(state, 0xF0000000u, 0x100001u, too_large),
        "oversized buffer read rejected");
  check(!debug_state_read_address(state, 0xE0000000u + sizeof(Machine), 4,
                                  too_large),
        "read beyond state region rejected");

  arena_destroy(arena);
}

static void test_debug_state_dirty() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  u64 cycles = machine->cpu.cycles_total;
  u32 scanline = machine->gpu.scanline;
  u32 spu_accum = machine->spu.cycle_accum;
  u32 cd_position = machine->cdrom.position_lba;

  DebugState* state = debug_state_create(arena, machine);
  check(machine->cpu.cycles_total == cycles, "create does not advance cycles");
  check(machine->gpu.scanline == scanline, "create does not advance gpu");
  check(machine->spu.cycle_accum == spu_accum, "create does not advance spu");
  check(machine->cdrom.position_lba == cd_position,
        "create does not advance cdrom");

  machine->gpu.status = 0x10000000;
  DebugFieldView view = {};
  check(debug_state_get(state, "gpu.status", &view), "dirty initial read");
  check(view.data && *(u32 const*)view.data == 0x10000000,
        "dirty initial value");

  machine->gpu.status = 0x20000000;
  check(debug_state_get(state, "gpu.status", &view), "dirty cached read");
  check(view.data && *(u32 const*)view.data == 0x10000000,
        "mirror caches until invalidated");

  debug_state_invalidate_subsystem(state, DebugSubsystem::Gpu);
  check(debug_state_get(state, "gpu.status", &view), "dirty refreshed read");
  check(view.data && *(u32 const*)view.data == 0x20000000,
        "mirror refreshes after invalidate");
  check(debug_state_get(state, "gpu.status", &view), "dirty repeated read");
  check(view.data && *(u32 const*)view.data == 0x20000000,
        "repeated read is identical");

  debug_state_invalidate(state);
  check(debug_state_get(state, "gpu.status", &view), "dirty full invalidate");
  check(view.data && *(u32 const*)view.data == 0x20000000,
        "full invalidate refreshes");

  check(machine->cpu.cycles_total == cycles, "reads do not advance cycles");
  check(machine->gpu.scanline == scanline, "reads do not advance gpu");
  check(machine->spu.cycle_accum == spu_accum, "reads do not advance spu");
  check(machine->cdrom.position_lba == cd_position,
        "reads do not advance cdrom");

  arena_destroy(arena);
}

struct DecodeCapture {
  u32 count;
  bool saw_dma_ready;
  bool dma_ready;
  bool saw_display_enabled;
  bool display_enabled;
  bool saw_repeat;
  bool repeat;
  bool saw_select;
  bool select_pressed;
  bool saw_cross;
  bool cross_pressed;
  bool saw_directory;
  bool directory;
  bool saw_start;
  bool saw_trigger;
  bool saw_attack_exponential;
  bool saw_cd_error;
  bool saw_tx_enable;
};

static void capture_decode(void* ctx, Str name, Str value) {
  DecodeCapture* capture = (DecodeCapture*)ctx;
  capture->count++;
  if (name == "dma_ready") {
    capture->saw_dma_ready = true;
    capture->dma_ready = value == "1";
  } else if (name == "display_enabled") {
    capture->saw_display_enabled = true;
    capture->display_enabled = value == "1";
  } else if (name == "repeat") {
    capture->saw_repeat = true;
    capture->repeat = value == "1";
  } else if (name == "select") {
    capture->saw_select = true;
    capture->select_pressed = value == "1";
  } else if (name == "cross") {
    capture->saw_cross = true;
    capture->cross_pressed = value == "1";
  } else if (name == "directory") {
    capture->saw_directory = true;
    capture->directory = value == "1";
  } else if (name == "start") {
    capture->saw_start = true;
  } else if (name == "trigger") {
    capture->saw_trigger = true;
  } else if (name == "attack_exponential") {
    capture->saw_attack_exponential = value == "1";
  } else if (name == "cause") {
    capture->saw_cd_error = value == "error";
  } else if (name == "tx_enable") {
    capture->saw_tx_enable = value == "1";
  }
}

static void test_debug_state_decode() {
  DecodeCapture gpu = {};
  check(debug_state_decode(DebugDecoder::GpuStatus, 0x4D802000, capture_decode,
                           &gpu),
        "gpu status decoded");
  check(gpu.count > 0 && gpu.saw_dma_ready && gpu.dma_ready, "gpu dma ready");
  check(gpu.saw_display_enabled && !gpu.display_enabled,
        "gpu display disabled");

  DecodeCapture timer = {};
  check(debug_state_decode(DebugDecoder::TimerMode, 0x0045, capture_decode,
                           &timer),
        "timer mode decoded");
  check(timer.saw_repeat && timer.repeat, "timer repeat bit");

  DecodeCapture pad = {};
  check(debug_state_decode(DebugDecoder::PadButtons, 0xFFFE, capture_decode,
                           &pad),
        "pad buttons decoded");
  check(pad.saw_select && pad.select_pressed, "select is pressed");
  check(pad.saw_cross && !pad.cross_pressed, "cross is released");

  DecodeCapture card = {};
  check(debug_state_decode(DebugDecoder::MemoryCardFlag, 0x08, capture_decode,
                           &card),
        "memory card flag decoded");
  check(card.saw_directory && card.directory, "memory card directory flag");

  DecodeCapture dma = {};
  check(debug_state_decode(DebugDecoder::DmaChcr, 0x11000000, capture_decode,
                           &dma),
        "dma chcr decoded");
  check(dma.saw_start && dma.saw_trigger, "dma start and trigger");

  DecodeCapture spu = {};
  check(
      debug_state_decode(DebugDecoder::SpuAdsr1, 0x8000, capture_decode, &spu),
      "spu adsr decoded");
  check(spu.saw_attack_exponential, "spu attack exponential");

  DecodeCapture cd = {};
  check(debug_state_decode(DebugDecoder::CdromCause, 5, capture_decode, &cd),
        "cdrom cause decoded");
  check(cd.saw_cd_error, "cdrom error cause");

  DecodeCapture sio = {};
  check(debug_state_decode(DebugDecoder::Sio0Ctrl, 1, capture_decode, &sio),
        "sio0 ctrl decoded");
  check(sio.saw_tx_enable, "sio0 tx enable");

  DecodeCapture sio_stat = {};
  check(debug_state_decode(DebugDecoder::Sio0Stat, 0x0203, capture_decode,
                           &sio_stat),
        "sio0 stat decoded");
  check(sio_stat.count > 0, "sio0 stat fields");

  DecodeCapture none = {};
  check(!debug_state_decode(DebugDecoder::None, 0, capture_decode, &none),
        "no decoder returns false");
}

static void test_debug_state_exclusions() {
  u32 excluded = 0;
  bool saw_included_pointer = false;
  for (u32 i = 0; i < debug_state_struct_count(); i++) {
    DebugStructDesc const* desc = debug_state_struct_at(i);
    for (u32 field_index = 0; field_index < desc->field_count; field_index++) {
      DebugFieldDesc const* field = &desc->fields[field_index];
      if (field->kind == DebugFieldKind::Excluded) {
        check(field->exclusion && field->exclusion[0] != 0,
              "excluded field has a reason");
        check(field->category == DebugFieldCategory::Excluded,
              "excluded field category");
        excluded++;
      } else {
        check(field->exclusion == nullptr, "included field has no exclusion");
      }
      if (field->type == DebugValueType::Pointer ||
          field->type == DebugValueType::Function ||
          field->type == DebugValueType::File) {
        if (field->kind != DebugFieldKind::Excluded) {
          saw_included_pointer = true;
        }
      }
    }
  }
  check(excluded > 0, "exclusion manifest is not empty");
  check(!saw_included_pointer, "pointer and handle fields are excluded");
}

struct DiffCapture {
  u32 count;
  bool saw_gpu_status;
  bool saw_cpu_pc;
  bool saw_spu_pitch;
  bool saw_before_and_after;
};

static void capture_diff(void* ctx, DebugDiffView const& view) {
  DiffCapture* capture = (DiffCapture*)ctx;
  capture->count++;
  Str path{view.path, view.path_len};
  if (path == "gpu.status") {
    capture->saw_gpu_status = true;
  } else if (path == "cpu.pc") {
    capture->saw_cpu_pc = true;
  } else if (path == "spu.voice[3].pitch_reg") {
    capture->saw_spu_pitch = true;
  }
  if (view.before && view.after) {
    capture->saw_before_and_after = true;
  }
}

static void test_debug_state_snapshots() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);
  u32 all = ((u32)1 << (u32)DebugSubsystem::Count) - 1u;

  machine->gpu.status = 0x11111111;
  machine->cpu.pc = 0x80010000;
  machine->spu.voice[3].pitch_reg = 0x1234;
  debug_state_invalidate(state);
  check(debug_state_snapshot_save(state, 0, all), "snapshot 0 saved");
  DebugSnapshot const* first = debug_state_snapshot_get(state, 0);
  check(first && first->schema_version == 1, "snapshot schema tag");
  check(first->build_tag == debug_state_build_tag(), "snapshot build tag");
  check(first->subsystem_mask == all, "snapshot mask");
  check(first->data_size == (u32)DebugSubsystem::Count * DEBUG_SUBSYSTEM_STRIDE,
        "snapshot data size");

  u32 const* snapshot_status =
      (u32 const*)(first->data +
                   (u32)DebugSubsystem::Gpu * DEBUG_SUBSYSTEM_STRIDE +
                   offsetof(Gpu, status));
  check(*snapshot_status == 0x11111111, "snapshot gpu status");
  u16 const* snapshot_pitch =
      (u16 const*)(first->data +
                   (u32)DebugSubsystem::Spu * DEBUG_SUBSYSTEM_STRIDE +
                   offsetof(Spu, voice) + 3 * sizeof(SpuVoice) +
                   offsetof(SpuVoice, pitch_reg));
  check(*snapshot_pitch == 0x1234, "snapshot spu voice");

  machine->gpu.status = 0x22222222;
  machine->cpu.pc = 0x80020000;
  debug_state_invalidate(state);
  check(debug_state_snapshot_save(state, 1, all), "snapshot 1 saved");
  DebugSnapshot const* second = debug_state_snapshot_get(state, 1);
  check(second != nullptr, "snapshot 1 present");

  DiffCapture diff = {};
  check(debug_state_diff(first, second, capture_diff, &diff), "snapshot diff");
  check(diff.saw_gpu_status && diff.saw_cpu_pc, "snapshot diff changed fields");
  check(!diff.saw_spu_pitch, "snapshot diff omits unchanged field");
  check(diff.saw_before_and_after, "snapshot diff carries values");

  DebugSnapshot fake = *second;
  fake.build_tag ^= 1u;
  check(!debug_state_diff(first, &fake, capture_diff, &diff),
        "mismatched tags rejected");
  check(!debug_state_snapshot_save(state, DEBUG_SNAPSHOT_SLOTS, all),
        "snapshot store is bounded");
  check(debug_state_snapshot_get(state, DEBUG_SNAPSHOT_SLOTS) == nullptr,
        "out-of-range snapshot is absent");

  arena_destroy(arena);
}

static void test_debug_state_integration() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->device_cycles = 11;
  machine->bus.bios_cycles = 33;
  machine->cache.block_count = 9;
  machine->cpu.pc = 0x00100000;
  machine->gpu.status = 0x12345678;
  machine->timers.channel[0].counter = 0x1111;
  machine->dma.channel[0].madr = 0x1F800000;
  machine->interrupts.mask = 0x00000003;
  machine->spu.voice[0].pitch_reg = 0x2222;
  machine->cdrom.position_lba = 0x3333;
  machine->mdec.output_bytes = 0x4444;
  machine->sio0.port[0].pad.state.buttons = 0xFFFE;
  machine->cdrom.disc.track_count = 1;
  machine->cpu.gte.flag = 0x5555;
  debug_state_invalidate(state);

  DebugFieldView view = {};
  struct Check {
    Str path;
    u64 expected;
    u32 size;
  } checks[] = {
      {"machine.device_cycles", 11, 4},
      {"bus.bios_cycles", 33, 1},
      {"cache.block_count", 9, 4},
      {"cpu.pc", 0x00100000, 4},
      {"gpu.status", 0x12345678, 4},
      {"timers.channel[0].counter", 0x1111, 2},
      {"dma.channel[0].madr", 0x1F800000, 4},
      {"interrupts.mask", 0x00000003, 4},
      {"spu.voice[0].pitch_reg", 0x2222, 2},
      {"cdrom.position_lba", 0x3333, 4},
      {"mdec.output_bytes", 0x4444, 8},
      {"sio0.port[0].pad.state.buttons", 0xFFFE, 2},
      {"disc.track_count", 1, 8},
      {"gte.flag", 0x5555, 4},
  };
  for (Check const& check_item : checks) {
    check(debug_state_get(state, check_item.path, &view),
          "integration field path");
    check(view.data != nullptr && view.size == check_item.size,
          "integration field size");
    u64 value = 0;
    std::memcpy(&value, view.data, view.size);
    check(value == check_item.expected, "integration field value");
  }

  bus_write32(&machine->bus, 0x00100000, 0);
  machine->cpu.pc = 0x00100000;
  machine->cpu.next_pc = 0x00100004;
  machine->cpu.current_pc = 0x00100000;
  machine->cpu.delay_next = false;
  machine->cpu.in_delay_slot = false;
  machine->cpu.pending_load.valid = false;
  machine->cpu.exception_taken = false;
  machine_step(machine);
  debug_state_invalidate(state);

  check(debug_state_get(state, "cpu.pc", &view), "stepped cpu pc path");
  check(view.data && *(u32 const*)view.data == 0x00100004,
        "stepped cpu pc value");
  check(debug_state_get(state, "cpu.cycles_total", &view),
        "stepped cycle path");
  check(view.data && *(u64 const*)view.data > 0, "stepped cycle value");
  check(debug_state_get(state, "spu.voice[0].pitch_reg", &view),
        "stepped spu path");
  check(view.data && *(u16 const*)view.data == 0x2222, "stepped spu value");

  arena_destroy(arena);
}

static void test_debug_state_passive() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->spu.fifo_count = 3;
  machine->spu.fifo[0] = 0x1111;
  machine->spu.transfer_address = 0x1234;
  machine->cdrom.data_pos = 7;
  machine->cdrom.pending_count = 2;
  machine->cdrom.sector_timer = 12345;
  machine->cdrom.cause = 5;
  debug_state_invalidate(state);

  DebugFieldView view = {};
  check(debug_state_get(state, "spu.fifo_count", &view), "spu fifo count path");
  check(view.data && *(u32 const*)view.data == 3, "spu fifo count value");
  check(debug_state_get(state, "spu.fifo[0]", &view), "spu fifo value path");
  check(view.data && *(u16 const*)view.data == 0x1111, "spu fifo value");
  check(debug_state_get(state, "cdrom.data_pos", &view), "cdrom data pos path");
  check(view.data && *(u16 const*)view.data == 7, "cdrom data pos value");
  check(debug_state_get(state, "cdrom.cause", &view), "cdrom cause path");
  check(view.data && *view.data == 5, "cdrom cause value");

  check(machine->spu.fifo_count == 3, "spu fifo count unchanged");
  check(machine->spu.fifo[0] == 0x1111, "spu fifo unchanged");
  check(machine->spu.transfer_address == 0x1234, "spu transfer unchanged");
  check(machine->cdrom.data_pos == 7, "cdrom data pos unchanged");
  check(machine->cdrom.pending_count == 2, "cdrom pending unchanged");
  check(machine->cdrom.sector_timer == 12345, "cdrom timer unchanged");
  check(machine->cdrom.cause == 5, "cdrom cause unchanged");

  arena_destroy(arena);
}

struct DebugFieldCounter {
  u32 count;
  u32 excluded;
  u32 children;
};

static void count_debug_field(void* ctx, DebugFieldView const& view) {
  DebugFieldCounter* counter = (DebugFieldCounter*)ctx;
  counter->count++;
  if (view.kind == DebugFieldKind::Excluded) {
    counter->excluded++;
  }
  if (view.kind == DebugFieldKind::Child) {
    counter->children++;
  }
}

static void test_debug_state() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugState* state = debug_state_create(arena, machine);

  machine->gpu.status = 0x14802000;
  machine->spu.voice[3].pitch_reg = 0x1234;
  machine->timers.channel[0].mode = 0x0045;
  machine->cpu.pc = 0x80010000;

  check(debug_state_schema_version() == 1, "debug schema version");
  check(debug_state_build_tag() != 0, "debug build tag");
  check(debug_state_region_count() == 20, "debug region count");
  check(debug_state_struct_count() > 20, "debug struct count");

  DebugFieldView view = {};
  check(debug_state_get(state, "gpu.status", &view), "gpu status path");
  check(view.kind == DebugFieldKind::Scalar, "gpu status kind");
  check(view.type == DebugValueType::U32, "gpu status type");
  check(view.offset == offsetof(Gpu, status), "gpu status offset");
  check(view.data && *(u32 const*)view.data == 0x14802000, "gpu status value");

  check(debug_state_get(state, "spu.voice[3].pitch_reg", &view),
        "spu voice path");
  check(view.offset == offsetof(Spu, voice) + 3 * sizeof(SpuVoice) +
                           offsetof(SpuVoice, pitch_reg),
        "spu voice offset");
  check(view.data && *(u16 const*)view.data == 0x1234, "spu voice value");

  check(debug_state_get(state, "timers.channel[0].mode", &view),
        "timer mode path");
  check(view.data && *(u16 const*)view.data == 0x0045, "timer mode value");

  check(debug_state_get(state, "machine.cpu.pc", &view), "machine cpu pc path");
  check(view.subsystem == DebugSubsystem::Cpu, "machine cpu pc subsystem");
  check(view.data && *(u32 const*)view.data == 0x80010000,
        "machine cpu pc value");

  check(debug_state_get(state, "gte.sxy[1][1]", &view), "gte rank two path");
  check(view.offset == offsetof(Gte, sxy) + 3 * sizeof(s16),
        "gte rank two offset");

  check(!debug_state_get(state, "gpu.nope", &view), "invalid field rejected");
  check(!debug_state_get(state, "spu.voice[24]", &view),
        "invalid index rejected");
  check(!debug_state_get(state, "nope.gpu", &view),
        "invalid subsystem rejected");

  check(debug_state_get(state, "gpu.vram", &view), "excluded field path");
  check(view.kind == DebugFieldKind::Excluded && view.data == nullptr,
        "excluded field has no data");
  check(view.exclusion && std::strcmp(view.exclusion, "host pointer") == 0,
        "excluded field reason");

  DebugFieldCounter gpu_fields = {};
  debug_state_list(state, "gpu", 1, DebugFieldCategory::Count, 0,
                   count_debug_field, &gpu_fields);
  check(gpu_fields.count > 10, "gpu fields listed");
  check(gpu_fields.excluded > 0, "gpu exclusions listed");

  DebugFieldCounter guest_cpu = {};
  debug_state_list(state, "cpu", 1, DebugFieldCategory::Guest, 0,
                   count_debug_field, &guest_cpu);
  DebugFieldCounter all_cpu = {};
  debug_state_list(state, "cpu", 1, DebugFieldCategory::Count, 0,
                   count_debug_field, &all_cpu);
  check(guest_cpu.count > 0, "guest cpu fields listed");
  check(all_cpu.count > guest_cpu.count, "guest filter omits cpu internals");

  DebugFieldCounter voices = {};
  debug_state_list(state, "spu.voice", 2, DebugFieldCategory::Count, 2,
                   count_debug_field, &voices);
  check(voices.count > 2, "voice array expands within the limit");

  DebugRegionInfo const* region = nullptr;
  u32 region_offset = 0;
  check(debug_state_region_lookup(0xE0030000u + offsetof(Gpu, status), &region,
                                  &region_offset),
        "state region lookup");
  check(region && region->subsystem == DebugSubsystem::Gpu &&
            region_offset == offsetof(Gpu, status),
        "state region identifies gpu status");

  u32 status = 0;
  check(debug_state_read_address(state, 0xE0030000u + offsetof(Gpu, status), 4,
                                 &status),
        "state read by address");
  check(status == 0x14802000, "state read by address value");

  machine->gpu.vram[0] = 0xBEEF;
  u16 pixel = 0;
  check(debug_state_read_address(state, 0xF0000000u, 2, &pixel), "vram read");
  check(pixel == 0xBEEF, "vram read value");

  machine->gpu.status = 0x11111111;
  debug_state_invalidate_subsystem(state, DebugSubsystem::Gpu);
  check(debug_state_get(state, "gpu.status", &view),
        "gpu status after invalidate");
  check(view.data && *(u32 const*)view.data == 0x11111111,
        "gpu status refreshed");

  arena_destroy(arena);
}

static char const* TEST_LOG_PATH = "slopstation_test_log.txt";

static Str read_test_log(Arena* arena) {
  Str data;
  if (!file_read(arena, str_from_cstr(TEST_LOG_PATH), &data)) {
    return Str{};
  }
  return data;
}

static void test_log() {
  Arena* arena = arena_create(4 << 20);
  DEFER({ arena_destroy(arena); });

  std::remove(TEST_LOG_PATH);

  // Filtering, including a per-channel override.
  slop::log::init(slop::log::Level::Info);
  check(!slop::log::enabled(slop::log::Channel::Gpu, slop::log::Level::Debug),
        "debug filtered at info");
  check(slop::log::enabled(slop::log::Channel::Gpu, slop::log::Level::Info),
        "info passes at info");
  slop::log::set_level(slop::log::Channel::Gpu, slop::log::Level::Off);
  check(
      !slop::log::enabled(slop::log::Channel::Gpu, slop::log::Level::Critical),
      "off silences a channel");
  slop::log::set_level(slop::log::Channel::Gpu, slop::log::Level::Info);

  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 0),
        "file sink opens");

  u32 line = (u32)__LINE__ + 1;
  LOG_INFO(Gpu, "source check {}", 7);
  LOG_DEBUG(Gpu, "filtered debug");
  LOG_TRACE(Cpu, "filtered trace");
  slop::log::shutdown();

  Str text = read_test_log(arena);
  check(text.len > 0, "log file has content");
  check(str_contains(text, "source check 7"), "message written");
  check(!str_contains(text, "filtered debug"), "debug record filtered");
  check(!str_contains(text, "filtered trace"), "trace record filtered");
  check(str_contains(text, "test_base.cpp"), "source file recorded");
  std::string expected = std::format("test_base.cpp:{}", line);
  check(str_contains(text, str_from_cstr(expected.c_str())),
        "source line recorded");
  check(str_contains(text, "gpu"), "channel recorded");

  // One channel raised above the default.
  slop::log::init(slop::log::Level::Warning);
  slop::log::set_level(slop::log::Channel::Cdrom, slop::log::Level::Trace);
  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 0),
        "file sink reopens");
  LOG_TRACE(Cdrom, "cdrom raised");
  LOG_TRACE(Gpu, "gpu stays quiet");
  slop::log::shutdown();
  text = read_test_log(arena);
  check(str_contains(text, "cdrom raised"), "raised channel writes");
  check(!str_contains(text, "gpu stays quiet"), "other channels stay filtered");

  // Size cap: the file keeps the newest records and never holds the first.
  std::remove(TEST_LOG_PATH);
  slop::log::init(slop::log::Level::Info);
  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 400),
        "capped sink opens");
  for (u32 i = 0; i < 60; i++) {
    LOG_INFO(Core, "cap record id={:04}", i);
  }
  slop::log::shutdown();
  text = read_test_log(arena);
  check(text.len <= 500, "capped file stays near the cap");
  check(!str_contains(text, "id=0000"), "oldest record was dropped");
  check(str_contains(text, "id=0059"), "newest record survives");

  // An unusable path is reported, not fatal.
  slop::log::init(slop::log::Level::Info);
  check(!slop::log::add_file_sink(
            str_from_cstr("slopstation_no_such_dir/none.log"), 0),
        "bad file path reported");
  slop::log::shutdown();

  // Concurrent writers produce whole lines only.
  std::remove(TEST_LOG_PATH);
  slop::log::init(slop::log::Level::Info);
  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 0),
        "thread sink opens");
  std::thread first([]() {
    for (u32 i = 0; i < 100; i++) {
      LOG_INFO(Machine, "thread a {}=end", i);
    }
  });
  std::thread second([]() {
    for (u32 i = 0; i < 100; i++) {
      LOG_INFO(Machine, "thread b {}=end", i);
    }
  });
  first.join();
  second.join();
  slop::log::shutdown();
  text = read_test_log(arena);
  u32 ends = 0;
  for (iz i = 0; i < text.len; i++) {
    if (text.data[i] == '=') {
      ends++;
    }
  }
  check(ends == 200, "every concurrent record is one line");

  // A record larger than the format buffer keeps only the truncated bytes.
  std::remove(TEST_LOG_PATH);
  slop::log::init(slop::log::Level::Info);
  check(slop::log::add_file_sink(str_from_cstr(TEST_LOG_PATH), 0),
        "truncation sink opens");
  {
    char long_message[4096];
    mem_set(long_message, 'A', (iz)sizeof(long_message));
    LOG_INFO(Host, "{}", std::string_view{long_message, sizeof(long_message)});
  }
  slop::log::shutdown();
  text = read_test_log(arena);
  check(text.len > 0 && text.len < 1200, "long record truncates at the buffer");

  std::remove(TEST_LOG_PATH);
}

static void test_timer_deadlines() {
  Timers timers{};
  timers_reset(&timers);

  // Park every channel on a path with no tick deadline: Timer0 waiting for
  // the first hblank, Timer1 on the hblank source, Timer2 gated stopped.
  timers.channel[0].mode = 7;      // GATF=1, GATM=3, not started
  timers.channel[1].mode = 1 << 8; // EXTC hblank source
  timers.channel[2].mode = 1;      // GATF=1, GATM=0
  check(timers_next_event_cycles(&timers) == 0xFFFFFFFFu,
        "no timer deadline when GPU/stopped channels remain");
  timers.channel[1].pulse_restore = true;
  check(timers_next_event_cycles(&timers) == 1,
        "pulse restore schedules the next cycle");
  timers.channel[1].pulse_restore = false;

  // System-clock compare.
  timers_reset(&timers);
  timers.channel[0].mode = 0;
  timers.channel[0].counter = 0;
  timers.channel[0].target = 100;
  check(timers_next_event_cycles(&timers) == 100,
        "system clock compare deadline");
  timers.channel[0].counter = 50;
  timers.channel[0].target = 50;
  check(timers_next_event_cycles(&timers) == 65485,
        "target equal to counter waits for overflow first");
  timers.channel[0].counter = 0xFF00;
  timers.channel[0].target = 0;
  check(timers_next_event_cycles(&timers) == 255,
        "overflow deadline from near the top");

  // Timer2 prescaler with a partial remainder.
  timers_reset(&timers);
  timers.channel[0].mode = 7;
  timers.channel[1].mode = 1 << 8;
  timers.channel[2].mode = 1 << 9; // PSCL
  timers.channel[2].counter = 0;
  timers.channel[2].target = 100;
  timers.channel[2].sub_cycles = 3;
  check(timers_next_event_cycles(&timers) == 797,
        "prescaler deadline accounts for sub-cycle remainder");

  // Timer0 dotclock source with a partial accumulator.
  timers_reset(&timers);
  timers.channel[0].mode = 1 << 8; // EXTC dotclock
  timers.channel[0].counter = 0;
  timers.channel[0].target = 10;
  timers.channel[0].ext_accumulator = 5;
  timers.channel[1].mode = 1 << 8;
  timers.channel[2].mode = 1;
  check(timers_next_event_cycles(&timers) == 6,
        "dotclock deadline accounts for accumulator remainder");

  timers_reset(&timers);
  check(!timers_needs_hblank(&timers) && !timers_needs_vblank(&timers),
        "default timers need no GPU events");
  timers.channel[0].mode = 3; // GATF=1, GATM=1
  check(timers_needs_hblank(&timers) && !timers_needs_vblank(&timers),
        "Timer0 hblank gating needs scanline edges");
  timers_reset(&timers);
  timers.channel[1].mode = 3; // GATF=1, GATM=1
  check(!timers_needs_hblank(&timers) && timers_needs_vblank(&timers),
        "Timer1 vblank gating needs VBlank edges");
  timers_reset(&timers);
  timers.channel[1].mode = 1 << 8;
  check(timers_needs_hblank(&timers) && !timers_needs_vblank(&timers),
        "Timer1 hblank source needs scanline edges");
}

static void test_gpu_deadlines() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Gpu* gpu = &machine->gpu;

  check(gpu_next_scanline_cycles(gpu) == (GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u,
        "gpu next scanline from a clean line");
  machine->gpu.line_accumulator = GPU_NTSC_LINE_HALF_CYCLES - 1;
  check(gpu_next_scanline_cycles(gpu) == 1, "gpu next scanline at line end");

  // Reset GPU: scanline 0, default Y1=0x10/Y2=0x100 in a 263-line field.
  gpu_reset(gpu);
  u64 const vblank_cycles = ((u64)0x100 * GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u;
  u64 const field_cycles =
      ((u64)GPU_NTSC_FIELD_LINES * GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u;
  check(gpu_next_deadline_cycles(gpu, true) ==
            (GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u,
        "hblank consumer keeps the next scanline deadline");
  check(gpu_next_deadline_cycles(gpu, false) == (u32)vblank_cycles,
        "coalesced GPU deadline lands on the next VBlank start");
  check(gpu_next_deadline_cycles(gpu, false) < (u32)field_cycles,
        "VBlank deadline precedes the field wrap");

  // A field with no VBlank transition falls back to the field boundary.
  gpu_reset(gpu);
  gpu->display_v_start = 0;
  gpu->display_v_end = 0;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)field_cycles,
        "GPU deadline falls back to the field boundary without VBlank");

  // Wrapped display ranges place VBlank inside Y2..Y1; its rising edge is Y2.
  gpu_reset(gpu);
  gpu->display_v_start = 0x100;
  gpu->display_v_end = 0x10;
  u64 const wrapped_edge_cycles =
      ((u64)0x10 * GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)wrapped_edge_cycles,
        "wrapped display VBlank starts at Y2");

  // A VBlank that starts on the field wrap (Y2=0) still lands on the wrap.
  gpu_reset(gpu);
  gpu->display_v_start = 0x100;
  gpu->display_v_end = 0;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)field_cycles,
        "wrapped Y2=0 VBlank edge waits for the field wrap");
  gpu->display_v_start = (u32)GPU_NTSC_FIELD_LINES;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)field_cycles,
        "always-VBlank display falls back to the field boundary");

  // Mid-field scanlines distance to the next VBlank edge directly.
  gpu_reset(gpu);
  gpu->scanline = 64;
  u64 const mid_field_cycles =
      ((u64)(0x100 - 64) * GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u;
  check(gpu_next_deadline_cycles(gpu, false) == (u32)mid_field_cycles,
        "mid-field GPU deadline measures scanlines to Y2");
  gpu->scanline = GPU_NTSC_FIELD_LINES - 3u;
  check(gpu_next_deadline_cycles(gpu, false) ==
            (u32)(((u64)3u * GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u),
        "late-field deadline stops at the field wrap when no edge remains");

  arena_destroy(arena);
}

static void test_machine_scheduled_timer_materialize() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);

  timers_write(&machine->timers, 4, 0, 2);
  timers_write(&machine->timers, 8, 1000, 2);
  machine->bus.immediate = false;

  machine_run(machine, 5000, false);
  u64 const now = machine->cpu.cycles_total;
  u16 const counter = (u16)bus_read16(&machine->bus, 0x1F801100);
  check(counter == (u16)now,
        "scheduled timer read materializes the elapsed counter");
  u16 const mode = (u16)bus_read16(&machine->bus, 0x1F801104);
  check((mode & (1u << 11)) != 0,
        "scheduled timer read reports the compare flag at the access cycle");
  u16 const mode_again = (u16)bus_read16(&machine->bus, 0x1F801104);
  check((mode_again & (1u << 11)) == 0,
        "mode read clears the materialized compare flag");

  // Prepare an overflow inside a manual elapsed interval and materialize it
  // only on the next register read.
  bus_write16(&machine->bus, 0x1F801104, 0);
  bus_write16(&machine->bus, 0x1F801100, 0xFF00);
  machine->cpu.cycles_total += 300;
  u16 const overflow_counter = (u16)bus_read16(&machine->bus, 0x1F801100);
  check(overflow_counter == 45,
        "overflow resets the counter before later elapsed ticks");
  u16 const overflow_mode = (u16)bus_read16(&machine->bus, 0x1F801104);
  check((overflow_mode & (1u << 12)) != 0,
        "overflow flag materializes on the access cycle");

  // A write materializes elapsed time first and anchors the reset counter at
  // the write cycle, so later reads do not replay time from before the write.
  machine->cpu.cycles_total += 50;
  bus_write16(&machine->bus, 0x1F801104, 0);
  machine->cpu.cycles_total += 10;
  u16 const anchored = (u16)bus_read16(&machine->bus, 0x1F801100);
  check(anchored == 10,
        "timer mode write anchors the materialized cursor at the write cycle");

  arena_destroy(arena);
}

static void run_precise_until(Machine* machine, u64 target_cycles) {
  u32 guard = 0;
  while (machine->cpu.cycles_total < target_cycles && guard++ < 100'000'000u) {
    machine_step(machine);
  }
  // Starting a scheduled session flushes the precise path's residual timer
  // batch without running the CPU, so register reads compare exact state.
  (void)machine_run(machine, 0, false);
}

static void run_timer_differential(u16 const modes[3], u16 const targets[3],
                                   u16 const counters[3], u64 budget,
                                   bool quick_vblank, char const* label) {
  Arena* sched_arena = arena_create(64 << 20);
  Arena* precise_arena = arena_create(64 << 20);
  Machine* sched = machine_create(sched_arena, MachineConfig{});
  Machine* precise = machine_create(precise_arena, MachineConfig{});
  setup_nop_loop(sched, 0x00100000);
  setup_nop_loop(precise, 0x00100000);
  machine_set_spu_clock(sched, SpuClock::Host);
  machine_set_spu_clock(precise, SpuClock::Host);
  if (quick_vblank) {
    for (Machine* m : {sched, precise}) {
      m->gpu.display_v_start = 0;
      m->gpu.display_v_end = 10;
    }
  }
  for (u32 ch = 0; ch < 3; ch++) {
    u32 const base = ch * TIMERS_STRIDE;
    for (Machine* m : {sched, precise}) {
      timers_write(&m->timers, base + 4, modes[ch], 2);
      timers_write(&m->timers, base + 8, targets[ch], 2);
      timers_write(&m->timers, base + 0, counters[ch], 2);
      m->bus.immediate = false;
    }
  }

  machine_run(sched, budget, false);
  u64 const target_cycles = sched->cpu.cycles_total;
  run_precise_until(precise, target_cycles);
  check(precise->cpu.cycles_total == target_cycles,
        "precise timer reference reaches the scheduled cycle");

  for (u32 ch = 0; ch < 3; ch++) {
    u32 const counter_addr = 0x1F801100u + ch * (u32)TIMERS_STRIDE;
    u16 const sc = (u16)bus_read16(&sched->bus, counter_addr);
    u16 const pc = (u16)bus_read16(&precise->bus, counter_addr);
    check(sc == pc, label);
    u16 const sm = (u16)bus_read16(&sched->bus, counter_addr + 4);
    u16 const pm = (u16)bus_read16(&precise->bus, counter_addr + 4);
    check(sm == pm, label);
  }
  arena_destroy(sched_arena);
  arena_destroy(precise_arena);
}

static void test_machine_scheduled_timers_differential() {
  // Budgets are multiples of both the 64-cycle cache block and the 768-cycle
  // precise timer batch, so the precise path has no residual batch to flush.
  u16 system_modes[3] = {0, 0, 0};
  u16 compare_targets[3] = {1000, 0, 0};
  u16 compare_counters[3] = {0, 0, 0};
  run_timer_differential(system_modes, compare_targets, compare_counters, 2304,
                         false, "free-running compare matches precise");

  u16 overflow_targets[3] = {0, 0, 0};
  run_timer_differential(system_modes, overflow_targets, compare_counters,
                         69888, false, "overflow matches precise");

  u16 prescale_modes[3] = {0, 0, 1 << 9};
  run_timer_differential(prescale_modes, compare_targets, compare_counters,
                         19968, false, "prescaler matches precise");

  u16 dotclock_modes[3] = {1 << 8, 0, 0};
  run_timer_differential(dotclock_modes, compare_targets, compare_counters,
                         19968, false, "dotclock matches precise");

  u16 hblank_source_modes[3] = {0, 1 << 8, 0};
  run_timer_differential(hblank_source_modes, compare_targets, compare_counters,
                         9984, false, "Tim1 hblank source matches precise");

  u16 hblank_gate_modes[3] = {3, 0, 0};
  run_timer_differential(hblank_gate_modes, compare_targets, compare_counters,
                         9984, false, "Timer0 hblank gating matches precise");

  u16 vblank_gate_modes[3] = {0, 7, 0}; // Timer1 GATF=1, GATM=3
  run_timer_differential(vblank_gate_modes, compare_targets, compare_counters,
                         29952, true,
                         "Timer1 vblank gating start matches precise");
}

static void test_machine_scheduled_gpu_wakes() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);
  MachineProfile profile{};
  machine->profile = &profile;
  machine->gpu.frame_ready = false;

  machine_run(machine, 600'000, true);
  u64 const expected_field =
      ((u64)GPU_NTSC_FIELD_LINES * GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u;
  check(machine->gpu.frame_ready, "scheduled field completes under host clock");
  check(machine->cpu.cycles_total >= expected_field &&
            machine->cpu.cycles_total <= expected_field + BLOCK_MAX_OPS,
        "scheduled field cycles stay within one block");
  check(profile.services > 0 && profile.services < 100,
        "coalesced GPU and timer deadlines skip per-scanline wakes");

  // A timer consuming hblank ticks restores per-scanline GPU deadlines.
  machine_reset(machine);
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);
  profile = {};
  machine->profile = &profile;
  timers_write(&machine->timers, TIMERS_STRIDE + 4, 1 << 8, 2);
  timers_write(&machine->timers, TIMERS_STRIDE + 8, 0xFFFF, 2);
  machine->bus.immediate = false;
  machine_run(machine, 10'000, false);
  check(profile.services >= 4 && profile.services <= 8,
        "hblank timer drives one GPU wake per crossed scanline");
  u16 const timer1_count = (u16)bus_read16(&machine->bus, 0x1F801110);
  check(timer1_count == (u16)machine->gpu.hblank_count,
        "Timer1 hblank source receives every crossed scanline");

  // Trace sampling keeps its 768-cycle cap when no other deadlines exist.
  machine_reset(machine);
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);
  char const* trace_path = "slopstation_trace_sched_test.txt";
  std::remove(trace_path);
  TraceDev trace{};
  check(trace_dev_open(&trace, trace_path, 0), "scheduled trace opens");
  machine->trace_dev = &trace;
  machine->gpu.field_index = 0;
  machine_run(machine, 3000, false);
  check(trace.samples >= 3 && trace.samples <= 5,
        "trace deadline samples at the 768-cycle cap");
  trace_dev_field_end(&trace);
  trace_dev_close(&trace);
  machine->trace_dev = nullptr;
  std::remove(trace_path);

  arena_destroy(arena);
}

static void test_machine_scheduled_sio0() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);

  bus_write16(&machine->bus, 0x1F80104A, 0x0001);
  bus_write8(&machine->bus, 0x1F801040, 0x01);
  check(machine->sio0.irq_wait_cycles == SIO0_TRANSFER_CYCLES,
        "sio0 poll arms the controller window");
  machine->bus.immediate = false;

  machine_run(machine, SIO0_TRANSFER_CYCLES, false);
  u32 const irq7 = 1u << INTERRUPTS_IRQ_CONTROLLER;
  check(machine->cpu.cycles_total >= SIO0_TRANSFER_CYCLES &&
            machine->cpu.cycles_total <= SIO0_TRANSFER_CYCLES + BLOCK_MAX_OPS,
        "scheduled run stops at the sio0 window expiry");
  check((bus_read16(&machine->bus, 0x1F801070) & irq7) != 0,
        "sio0 request raised at window expiry");
  check((bus_read16(&machine->bus, 0x1F801044) & SIO0_STAT_IRQ) != 0,
        "sio0 status reports the materialized request");

  // Stale acknowledge before expiry does not cancel the window.
  Arena* stale_arena = arena_create(64 << 20);
  Machine* stale = machine_create(stale_arena, MachineConfig{});
  setup_nop_loop(stale, 0x00100000);
  machine_set_spu_clock(stale, SpuClock::Host);
  bus_write16(&stale->bus, 0x1F80104A, 0x0001);
  bus_write8(&stale->bus, 0x1F801040, 0x01);
  bus_write16(&stale->bus, 0x1F80104A, 0x0010); // stale ack
  stale->bus.immediate = false;
  machine_run(stale, SIO0_TRANSFER_CYCLES, false);
  check((bus_read16(&stale->bus, 0x1F801070) & irq7) != 0,
        "stale acknowledge leaves the sio0 window armed");

  // A later address byte re-arms a fresh window after the packet reset.
  bus_write16(&stale->bus, 0x1F80104A, 0x0003); // /CS high
  bus_write16(&stale->bus, 0x1F80104A, 0x0001); // falling /CS resets packet
  bus_write8(&stale->bus, 0x1F801040, 0x01);
  check(stale->sio0.irq_wait_cycles == SIO0_TRANSFER_CYCLES,
        "later sio0 byte re-arms the transfer window");

  // Reading status after a block overshoots the window materializes it.
  Arena* over_arena = arena_create(64 << 20);
  Machine* over = machine_create(over_arena, MachineConfig{});
  setup_nop_loop(over, 0x00100000);
  machine_set_spu_clock(over, SpuClock::Host);
  bus_write16(&over->bus, 0x1F80104A, 0x0001);
  bus_write8(&over->bus, 0x1F801040, 0x01);
  over->bus.immediate = false;
  machine_run(over, 1, false);
  over->cpu.cycles_total += SIO0_TRANSFER_CYCLES;
  u16 const stat = (u16)bus_read16(&over->bus, 0x1F801044);
  check((stat & SIO0_STAT_IRQ) != 0 && over->sio0.irq,
        "sio0 status read materializes a crossed window");
  bus_write16(&over->bus, 0x1F80104A, 0x0010);
  check(!over->sio0.irq, "materialized sio0 request clears through CTRL.4");

  arena_destroy(over_arena);
  arena_destroy(stale_arena);
  arena_destroy(arena);
}

static void setup_read_test_disc(Arena* arena, Disc* disc) {
  u8* data = push_array(arena, u8, 200 * DISC_USER_DATA_SIZE);
  *disc = {};
  disc->present = true;
  disc->file_count = 1;
  disc->files[0].map.data = data;
  disc->files[0].map.size = 200 * DISC_USER_DATA_SIZE;
  disc->files[0].sector_size = DISC_USER_DATA_SIZE;
  disc->track_count = 1;
  disc->tracks[0].number = 1;
  disc->tracks[0].mode = DiscTrackMode::Mode2;
  disc->tracks[0].end_lba = 200;
  disc->lead_out_lba = 200;
}

static void test_cdrom_deadlines() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  Machine* machine = machine_create(arena, MachineConfig{.disc = &disc});
  check(cdrom_next_event_cycles(&machine->cdrom) == 0xFFFFFFFFu,
        "idle disc contributes no CD-ROM deadline");
  machine_reset(machine);
  check(cdrom_next_event_cycles(&machine->cdrom) == 0xFFFFFFFFu,
        "empty drive contributes no CD-ROM deadline");

  machine->cdrom.command_timer = 123;
  check(cdrom_next_event_cycles(&machine->cdrom) == 123,
        "command pickup deadline");
  machine->cdrom.command_timer = 0;
  machine->cdrom.promote_timer = 45;
  check(cdrom_next_event_cycles(&machine->cdrom) == 45,
        "response promotion deadline");
  machine->cdrom.promote_timer = 0;
  machine->cdrom.seeking = true;
  machine->cdrom.seek_timer = CDROM_SEEK_CYCLES;
  check(cdrom_next_event_cycles(&machine->cdrom) == CDROM_SEEK_CYCLES,
        "seek completion deadline");
  machine->cdrom.seeking = false;
  machine->cdrom.reading = true;
  machine->cdrom.sector_timer = CDROM_SECTOR_CYCLES;
  check(cdrom_next_event_cycles(&machine->cdrom) == CDROM_SECTOR_CYCLES,
        "sector delivery deadline");
  machine->cdrom.reading = false;
  machine->cdrom.busy = true;
  machine->cdrom.command = CDROM_CMD_NOP;
  machine->cdrom.command_timer = 0;
  machine->cdrom.cause = CDROM_CAUSE_NONE;
  check(cdrom_next_event_cycles(&machine->cdrom) == 0,
        "runnable queued command reports zero deadline");
  machine->cdrom.cause = CDROM_CAUSE_ACK;
  check(cdrom_next_event_cycles(&machine->cdrom) == 0xFFFFFFFFu,
        "cause-visible idle drive reports no deadline");

  arena_destroy(arena);
}

static void test_machine_scheduled_cdrom() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  setup_read_test_disc(arena, &disc);
  MachineConfig config{.disc = &disc};
  Machine* machine = machine_create(arena, config);
  setup_nop_loop(machine, 0x00100000);
  machine_set_spu_clock(machine, SpuClock::Host);

  // Command pickup expires at the scheduled cycle.
  bus_write8(&machine->bus, 0x1F801801, CDROM_CMD_NOP);
  u32 const pickup = machine->cdrom.command_timer;
  check(pickup == CDROM_COMMAND_CYCLES + CDROM_DISC_PICKUP_EXTRA,
        "scheduled cd command arms the pickup timer");
  machine->bus.immediate = false;
  machine_run(machine, pickup, false);
  check(machine->cpu.cycles_total >= pickup &&
            machine->cpu.cycles_total <= pickup + BLOCK_MAX_OPS,
        "scheduled run stops at the cd pickup deadline");
  check(machine->cdrom.cause == CDROM_CAUSE_ACK && !machine->cdrom.busy,
        "cd command completes at pickup expiry");

  // A register read materializes an expired pickup timer without polling.
  Arena* mat_arena = arena_create(64 << 20);
  Machine* mat = machine_create(mat_arena, config);
  setup_nop_loop(mat, 0x00100000);
  machine_set_spu_clock(mat, SpuClock::Host);
  machine_run(mat, 1, false);
  bus_write8(&mat->bus, 0x1F801801, CDROM_CMD_NOP);
  u32 const pickup2 = mat->cdrom.command_timer;
  mat->bus.immediate = false;
  mat->cpu.cycles_total += pickup2;
  u8 const hsts = (u8)bus_read8(&mat->bus, 0x1F801800);
  check(mat->cdrom.cause == CDROM_CAUSE_ACK && (hsts & 0x80) == 0,
        "cd status read materializes an expired pickup timer");

  // Seek completion lands on the seek timer deadline.
  Arena* seek_arena = arena_create(64 << 20);
  Machine* seek = machine_create(seek_arena, config);
  setup_nop_loop(seek, 0x00100000);
  machine_set_spu_clock(seek, SpuClock::Host);
  Cdrom* sc = &seek->cdrom;
  sc->motor_on = true;
  sc->stat_motor = 1;
  sc->seeking = true;
  sc->stat_seeking = 1;
  sc->target_lba = 5;
  sc->seek_timer = CDROM_SEEK_CYCLES;
  seek->bus.immediate = false;
  machine_run(seek, CDROM_SEEK_CYCLES, false);
  check(seek->cpu.cycles_total >= (u64)CDROM_SEEK_CYCLES &&
            seek->cpu.cycles_total <=
                (u64)CDROM_SEEK_CYCLES + (u64)BLOCK_MAX_OPS,
        "scheduled run stops at seek completion");
  check(!sc->seeking && sc->stat_seeking == 0 && sc->position_lba == 5 &&
            sc->position_valid,
        "seek completes at its timer deadline");
  check(sc->cause == CDROM_CAUSE_COMPLETE, "seek completion becomes visible");

  // Active reading delivers sectors at the exact sector period.
  Arena* read_arena = arena_create(64 << 20);
  Disc read_disc{};
  setup_read_test_disc(read_arena, &read_disc);
  Machine* read = machine_create(read_arena, MachineConfig{.disc = &read_disc});
  setup_nop_loop(read, 0x00100000);
  machine_set_spu_clock(read, SpuClock::Host);
  Cdrom* rc = &read->cdrom;
  rc->motor_on = true;
  rc->stat_motor = 1;
  rc->position_lba = 0;
  rc->position_valid = true;
  rc->reading = true;
  rc->stat_reading = 1;
  rc->sector_timer = CDROM_SECTOR_CYCLES;
  read->bus.immediate = false;
  machine_run(read, CDROM_SECTOR_CYCLES, false);
  check(read->cpu.cycles_total >= (u64)CDROM_SECTOR_CYCLES &&
            read->cpu.cycles_total <=
                (u64)CDROM_SECTOR_CYCLES + (u64)BLOCK_MAX_OPS,
        "scheduled run stops at the sector period");
  check(rc->cause == CDROM_CAUSE_DATA && rc->position_lba == 1 &&
            rc->last_data_lba == 0,
        "first sector is ready at the sector period");
  machine_run(read, CDROM_SECTOR_CYCLES, false);
  check(rc->cause == CDROM_CAUSE_DATA && rc->position_lba == 2,
        "next sector period keeps the pending data cause and skips ahead");
  check(cdrom_next_event_cycles(rc) != 0xFFFFFFFFu,
        "active reading remains scheduled");

  // Clearing a visible cause runs a queued command immediately.
  Arena* clear_arena = arena_create(64 << 20);
  Machine* clear = machine_create(clear_arena, config);
  setup_nop_loop(clear, 0x00100000);
  machine_set_spu_clock(clear, SpuClock::Host);
  clear->cache.enabled = false;
  machine_run(clear, 1, false);
  Cdrom* cc = &clear->cdrom;
  cc->cause = CDROM_CAUSE_ACK;
  cc->busy = true;
  cc->command = CDROM_CMD_NOP;
  cc->command_timer = 0;
  cc->command_pickup = 0;
  cc->promote_timer = 0;
  cc->param_count = 0;
  bus_write8(&clear->bus, 0x1F801800, 1);
  bus_write8(&clear->bus, 0x1F801803, 0x07);
  check(cc->cause == CDROM_CAUSE_NONE &&
            cc->promote_timer == CDROM_PROMOTE_CYCLES,
        "clearing cause arms response promotion");
  machine_run(clear, 1, false);
  check(!cc->busy && cc->cause == CDROM_CAUSE_ACK,
        "queued command runs immediately after the cause clear");

  // A queued response still waits for the promotion timer.
  Arena* promo_arena = arena_create(64 << 20);
  Machine* promo = machine_create(promo_arena, config);
  setup_nop_loop(promo, 0x00100000);
  machine_set_spu_clock(promo, SpuClock::Host);
  Cdrom* pc = &promo->cdrom;
  pc->cause = CDROM_CAUSE_ACK;
  pc->pending_count = 1;
  pc->pending[0].cause = CDROM_CAUSE_COMPLETE;
  pc->pending[0].count = 1;
  pc->pending[0].bytes[0] = 0x42;
  bus_write8(&promo->bus, 0x1F801800, 1);
  bus_write8(&promo->bus, 0x1F801803, 0x07);
  pc->promote_timer = CDROM_PROMOTE_CYCLES;
  promo->bus.immediate = false;
  machine_run(promo, CDROM_PROMOTE_CYCLES, false);
  check(pc->cause == CDROM_CAUSE_COMPLETE,
        "queued response becomes visible at the promotion deadline");

  arena_destroy(promo_arena);
  arena_destroy(clear_arena);
  arena_destroy(read_arena);
  arena_destroy(seek_arena);
  arena_destroy(mat_arena);
  arena_destroy(arena);
}

static void test_machine_scheduled_integration() {
  Arena* sched_arena = arena_create(64 << 20);
  Arena* precise_arena = arena_create(64 << 20);
  Disc disc{};
  setup_read_test_disc(sched_arena, &disc);

  AudioFrameCounter sched_frames{};
  AudioFrameCounter precise_frames{};
  SpuAudioSink sched_sink{.push = count_audio_frames, .ctx = &sched_frames};
  SpuAudioSink precise_sink{.push = count_audio_frames, .ctx = &precise_frames};
  MachineConfig sched_config{.disc = &disc, .audio_sink = &sched_sink};
  MachineConfig precise_config{.disc = &disc, .audio_sink = &precise_sink};
  Machine* sched = machine_create(sched_arena, sched_config);
  Machine* precise = machine_create(precise_arena, precise_config);
  sched->scheduler_validate = true;
  setup_nop_loop(sched, 0x00100000);
  setup_nop_loop(precise, 0x00100000);
  mdec_load_tables(sched);
  mdec_load_tables(precise);

  // Timer0: repeating compare with target reset, toggle mode, and interrupt.
  for (Machine* m : {sched, precise}) {
    timers_write(&m->timers, 4, (1u << 3) | (1u << 4) | (1u << 6) | (1u << 7),
                 2);
    timers_write(&m->timers, 8, 1000, 2);
    // SIO0 controller poll arms the transfer window.
    bus_write16(&m->bus, 0x1F80104A, 0x0001);
    bus_write8(&m->bus, 0x1F801040, 0x01);
    // CD command pickup.
    bus_write8(&m->bus, 0x1F801801, CDROM_CMD_NOP);
    // DMA delay.
    m->dma.delay_active = true;
    m->dma.delay_cycles = 500;
  }

  MdecTestStream stream{};
  for (u32 block = 0; block < 6; block++) {
    mdec_test_block(&stream, 0, nullptr, nullptr, 0);
  }
  u32 const words = (stream.count + 1u) / 2u;
  for (Machine* m : {sched, precise}) {
    bus_write32(&m->bus, MDEC_BASE,
                (1u << 29) | (2u << 27) | (1u << 25) | words);
    for (u32 i = 0; i < words; i++) {
      u32 lo = stream.halfwords[i * 2u];
      u32 hi = (i * 2u + 1u < stream.count) ? stream.halfwords[i * 2u + 1u]
                                            : 0xFE00u;
      bus_write32(&m->bus, MDEC_BASE, lo | (hi << 16));
    }
    m->bus.immediate = false;
  }

  machine_run(sched, 95'232, false);
  u64 const target_cycles = sched->cpu.cycles_total;
  run_precise_until(precise, target_cycles);
  check(precise->cpu.cycles_total == target_cycles,
        "integration precise run reaches the scheduled cycle");

  for (u32 ch = 0; ch < 3; ch++) {
    u32 const counter_addr = 0x1F801100u + ch * (u32)TIMERS_STRIDE;
    check(bus_read16(&sched->bus, counter_addr) ==
              bus_read16(&precise->bus, counter_addr),
          "integration timer counter matches precise");
    check(bus_read16(&sched->bus, counter_addr + 4) ==
              bus_read16(&precise->bus, counter_addr + 4),
          "integration timer mode matches precise");
  }
  check(sched->interrupts.status == precise->interrupts.status,
        "integration interrupt status matches precise");
  check(sched->sio0.irq == precise->sio0.irq &&
            sched->sio0.irq_wait_cycles == precise->sio0.irq_wait_cycles,
        "integration sio0 request matches precise");
  check(sched->cdrom.cause == precise->cdrom.cause &&
            sched->cdrom.busy == precise->cdrom.busy &&
            sched->cdrom.command_timer == precise->cdrom.command_timer &&
            sched->cdrom.interrupt_spacing == precise->cdrom.interrupt_spacing,
        "integration cdrom state matches precise");
  check(!sched->dma.delay_active && !precise->dma.delay_active,
        "integration dma delay completed in both paths");
  check(sched->mdec.decoding == precise->mdec.decoding &&
            sched->mdec.output_bytes == precise->mdec.output_bytes &&
            sched->mdec.output_read == precise->mdec.output_read,
        "integration mdec completion matches precise");
  u32 const compare_bytes =
      (u32)(sched->mdec.output_bytes < 64 ? sched->mdec.output_bytes : 64);
  check(memcmp(sched->mdec.output, precise->mdec.output, compare_bytes) == 0,
        "integration mdec output matches precise");
  spu_flush(&sched->spu);
  spu_flush(&precise->spu);
  check(sched_frames.frames == precise_frames.frames && sched_frames.frames > 0,
        "integration spu frames match precise");
  check(sched->spu.cycle_accum == precise->spu.cycle_accum,
        "integration spu sample remainder matches precise");

  arena_destroy(sched_arena);
  arena_destroy(precise_arena);
}

static u32 raster_test_random(u32* state) {
  u32 x = *state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

static void test_raster_differential() {
  Arena* arena = arena_create(16 << 20);
  iz const vram_bytes = (iz)GPU_VRAM_PIXELS * (iz)sizeof(u16);
  iz const tag_bytes = (iz)GPU_VRAM_PIXELS * (iz)sizeof(u16);
  u16* ref_vram = push_array(arena, u16, GPU_VRAM_PIXELS);
  u16* cand_vram = push_array(arena, u16, GPU_VRAM_PIXELS);
  u16* ref_tags = push_array(arena, u16, GPU_VRAM_PIXELS);
  u16* cand_tags = push_array(arena, u16, GPU_VRAM_PIXELS);
  u32 rng = 0xC0FFEEu;
  for (iz i = 0; i < GPU_VRAM_PIXELS; i++) {
    u32 v = raster_test_random(&rng);
    // Keep a meaningful mix of transparent, alpha-tagged, and opaque texels.
    if ((v & 3u) == 0) {
      v = 0;
    }
    ref_vram[i] = (u16)v;
    ref_tags[i] = (u16)(i * 7u);
  }
  mem_copy(cand_vram, ref_vram, vram_bytes);
  mem_copy(cand_tags, ref_tags, tag_bytes);

  auto check_same = [&](char const* phase, u32 iteration) {
    if (memcmp(ref_vram, cand_vram, (iz)vram_bytes) == 0 &&
        memcmp(ref_tags, cand_tags, (iz)tag_bytes) == 0) {
      return;
    }
    iz pixel = 0;
    for (iz i = 0; i < GPU_VRAM_PIXELS; i++) {
      if (ref_vram[i] != cand_vram[i]) {
        pixel = i;
        break;
      }
    }
    std::println(stderr,
                 "FAIL: raster differential {} iteration {} pixel {} "
                 "ref {:04x} cand {:04x}",
                 phase, iteration, pixel, ref_vram[pixel], cand_vram[pixel]);
    std::abort();
  };

  for (u32 iteration = 0; iteration < 240; iteration++) {
    RasterState base{};
    base.tpage.value = raster_test_random(&rng);
    base.tpage.dither = raster_test_random(&rng) & 1u;
    base.tex_window.value = 0;
    if ((raster_test_random(&rng) & 3u) == 0) {
      base.tex_window.value = raster_test_random(&rng) & 0xFFFFu;
    }
    base.offset_x = (s32)(raster_test_random(&rng) % 41u) - 20;
    base.offset_y = (s32)(raster_test_random(&rng) % 41u) - 20;
    base.area_left = 0;
    base.area_top = 0;
    base.area_right = (s32)(raster_test_random(&rng) % 320u) + 1;
    base.area_bottom = (s32)(raster_test_random(&rng) % 280u) + 1;
    base.mask_set = (u8)(raster_test_random(&rng) & 1u);
    base.mask_check = (u8)(raster_test_random(&rng) & 1u);
    base.dfe = (u8)(raster_test_random(&rng) & 1u);
    base.interlace = (u8)(raster_test_random(&rng) & 3u);
    base.field_bit = (u8)(raster_test_random(&rng) & 1u);
    base.tag = (u16)raster_test_random(&rng);
    bool use_tags = (raster_test_random(&rng) & 1u) != 0;
    base.tags = use_tags ? ref_tags : nullptr;

    RasterPrim prim{};
    u32 kind = raster_test_random(&rng) % 10u;
    if (kind < 6) {
      prim.kind = PrimKind::Triangle;
      prim.count = 3;
    } else if (kind < 8) {
      prim.kind = PrimKind::Quad;
      prim.count = 4;
    } else {
      prim.kind = PrimKind::Rect;
      prim.count = 1;
    }
    prim.flags = (u16)(raster_test_random(&rng) & 0x3Fu);
    if (prim.kind == PrimKind::Rect) {
      prim.flags &= (u16)(PRIM_TEXTURED | PRIM_RAW | PRIM_SEMI | PRIM_FLIP_X |
                          PRIM_FLIP_Y);
      prim.size_x = (u16)(raster_test_random(&rng) % 64u);
      prim.size_y = (u16)(raster_test_random(&rng) % 64u);
    }
    prim.clut = (u16)raster_test_random(&rng);
    prim.tpage = (u16)raster_test_random(&rng);
    for (u32 i = 0; i < 4; i++) {
      prim.verts[i] = {
          (s32)(raster_test_random(&rng) % 360u) - 20,
          (s32)(raster_test_random(&rng) % 320u) - 20,
          (u8)raster_test_random(&rng),
          (u8)raster_test_random(&rng),
          (u8)raster_test_random(&rng),
          (u8)raster_test_random(&rng),
          (u8)raster_test_random(&rng),
      };
    }

    RasterState ref_state = base;
    ref_state.scalar_reference = 1;
    RasterState cand_state = base;
    cand_state.scalar_reference = 0;
    ref_state.tags = use_tags ? ref_tags : nullptr;
    cand_state.tags = use_tags ? cand_tags : nullptr;
    raster_draw(ref_vram, &ref_state, &prim);
    raster_draw(cand_vram, &cand_state, &prim);
    check_same("primitive", iteration);

    if ((iteration % 5u) == 0) {
      s32 x0 = (s32)(raster_test_random(&rng) % 400u) - 40;
      s32 y0 = (s32)(raster_test_random(&rng) % 320u) - 40;
      s32 x1 = x0 + (s32)(raster_test_random(&rng) % 401u) - 200;
      s32 y1 = y0 + (s32)(raster_test_random(&rng) % 301u) - 150;
      u32 c0 = raster_test_random(&rng);
      u32 c1 = raster_test_random(&rng);
      bool gouraud = (raster_test_random(&rng) & 1u) != 0;
      bool semi = (raster_test_random(&rng) & 1u) != 0;
      raster_draw_line(ref_vram, &ref_state, x0, y0, x1, y1, c0, c1, gouraud,
                       semi);
      raster_draw_line(cand_vram, &cand_state, x0, y0, x1, y1, c0, c1, gouraud,
                       semi);
      check_same("line", iteration);
    }
  }

  // Deterministic coverage of every specialized textured/Gouraud/semi/rect
  // path, including clipped edges, windows, dither phases, and source/
  // destination overlap. These run against the same scalar reference.
  RasterState structured{};
  structured.area_right = 319;
  structured.area_bottom = 239;
  auto draw_structured = [&](RasterPrim const& prim, RasterState const& state,
                             bool is_line, s32 x0 = 0, s32 y0 = 0,
                             s32 x1 = 0, s32 y1 = 0) {
    RasterState rs = state;
    RasterState cs = state;
    rs.scalar_reference = 1;
    cs.scalar_reference = 0;
    if (is_line) {
      raster_draw_line(ref_vram, &rs, x0, y0, x1, y1, 0x00123456u,
                       0x00C09878u, true, true);
      raster_draw_line(cand_vram, &cs, x0, y0, x1, y1, 0x00123456u,
                       0x00C09878u, true, true);
    } else {
      raster_draw(ref_vram, &rs, &prim);
      raster_draw(cand_vram, &cs, &prim);
    }
    check_same(is_line ? "structured line" : "structured primitive", 0);
  };

  for (u32 depth = 0; depth < 3; depth++) {
    for (u32 gouraud = 0; gouraud < 2; gouraud++) {
      for (u32 semi = 0; semi < 2; semi++) {
        for (u32 mode = 0; mode < 4; mode++) {
          RasterState st = structured;
          st.tpage.value = (depth << 7) | (mode << 5);
          st.tpage.dither = (u32)(gouraud ^ 1u);
          if ((depth + mode) & 1u) {
            st.tex_window.value = 0x00070003u; // mask x=3, mask y=0, offset
          }
          RasterPrim prim{};
          prim.kind = PrimKind::Triangle;
          prim.count = 3;
          prim.flags = (u16)(PRIM_TEXTURED | (gouraud ? PRIM_GOURAUD : 0) |
                             (semi ? PRIM_SEMI : 0));
          prim.clut = (u16)(256 << 6);
          prim.tpage = (u16)(mode << 5);
          prim.verts[0] = {-12, 4, 200, 100, 50, 0, 0};
          prim.verts[1] = {270, 4, 80, 220, 60, 255, 0};
          prim.verts[2] = {30, 248, 40, 180, 230, 0, 255};
          draw_structured(prim, st, false);
        }
      }
    }
  }
  for (u32 depth = 0; depth < 3; depth++) {
    for (u32 flip = 0; flip < 2; flip++) {
      RasterState st = structured;
      st.tpage.value = depth << 7;
      if (flip) {
        st.tex_window.value = 0x00030001u;
      }
      RasterPrim rect{};
      rect.kind = PrimKind::Rect;
      rect.count = 1;
      rect.flags =
          (u16)(PRIM_TEXTURED | (flip ? PRIM_SEMI : 0) |
                (flip ? PRIM_FLIP_X : 0) | (depth == 1 ? PRIM_RAW : 0));
      rect.clut = (u16)(256 << 6);
      rect.size_x = 73;
      rect.size_y = 41;
      rect.verts[0] = {-5, 7, 128, 128, 128, 3, 5};
      draw_structured(rect, st, false);
    }
  }
  RasterState dither_state = structured;
  dither_state.tpage.dither = 1;
  dither_state.mask_check = 1;
  dither_state.mask_set = 1;
  draw_structured(RasterPrim{}, dither_state, true, -15, 20, 300, 210);
  draw_structured(RasterPrim{}, dither_state, true, 300, 220, -10, -5);
  arena_destroy(arena);
}

static void test_raster_arithmetic() {
  for (s32 den = 1; den <= 1024; den++) {
    for (s32 num = -2048; num <= 2048; num++) {
      s32 q;
      s32 rem;
      raster_test_floor_divmod(num, den, &q, &rem);
      s32 expected_q = num / den;
      s32 expected_rem = num % den;
      if (expected_rem < 0) {
        expected_rem += den;
        expected_q--;
      }
      check(q == expected_q && rem == expected_rem,
            "floor_divmod fast path matches reference");
    }
  }
  u32 rng = 0x1234567u;
  for (u32 i = 0; i < 20000; i++) {
    s32 den = (s32)(raster_test_random(&rng) % 1100000u) + 1;
    if ((raster_test_random(&rng) & 1u) != 0) {
      den = -den;
    }
    s64 range = (s64)1 << (raster_test_random(&rng) % 47u);
    u64 r = ((u64)raster_test_random(&rng) << 32) |
            (u64)raster_test_random(&rng);
    s64 num = (s64)(r % (u64)range) - (range >> 1);
    if ((raster_test_random(&rng) & 7u) == 0) {
      num = ((s64)(s32)raster_test_random(&rng)) * 256;
    }
    check(raster_test_exact_div(num, den) == num / (s64)den,
          "reciprocal division matches signed truncation");
  }
  for (u32 i = 0; i < 4000; i++) {
    s32 den = (s32)(raster_test_random(&rng) % 1000000u) + 1;
    s64 num = 0;
    switch (i & 3u) {
    case 0:
      num = (s64)(s32)raster_test_random(&rng);
      break;
    case 1:
      num = (s64)(s32)raster_test_random(&rng) * 511ll;
      break;
    case 2:
      num = (s64)((raster_test_random(&rng) & 0xFFFFFu) << 12) -
            (s64)((raster_test_random(&rng) & 0xFFFFFu) << 11);
      break;
    default:
      num = ((s64)raster_test_random(&rng) << 20) -
            ((s64)raster_test_random(&rng) << 19);
      break;
    }
    s32 q;
    s32 rem;
    raster_test_floor_divmod(num, den, &q, &rem);
    s64 expected_q = num / (s64)den;
    s64 expected_rem = num % (s64)den;
    if (expected_rem < 0) {
      expected_rem += den;
      expected_q--;
    }
    check(q == (s32)expected_q && rem == (s32)expected_rem,
          "floor_divmod matches 64-bit reference");
  }
  // Edge denominator magnitudes and extreme reachable gradients.
  s64 edge_nums[] = {0, 1, -1, 255 * 256, -255 * 256, 260000ll * 256,
                     -260000ll * 256, (s64)1 << 46, -((s64)1 << 46)};
  s32 edge_dens[] = {1, -1, 2, -2, 3, -3, 511, -511, 1048575, -1048575};
  for (s32 den : edge_dens) {
    for (s64 num : edge_nums) {
      check(raster_test_exact_div(num, den) == num / (s64)den,
            "reciprocal division matches edge inputs");
    }
  }
}

int main() {
  test_str();
  test_bit_field();
  test_arena();
  test_defer();
  test_path_stem();
  test_guest_window();
  test_guest_window_layout();
  test_guest_window_mirrors();
  test_fastmem_coherence();
  test_bus_fastmem_surface();
  test_memory_map();
  test_gpu_display_start_x();
  test_machine_fastmem_fallback();
#if defined(_WIN32)
  test_guest_window_teardown_releases_reservation();
#endif
  test_sideload_mirror_window();
  test_settings_vsync();
  test_settings_fast_boot();
  test_md5();
  test_known_bios_table();
  test_bios_scan_directory();
  test_fast_boot_options();
  test_machine_lifetime();
  test_bus_cycles();
  test_bus_dram_ctrl();
  test_bus_generation();
  test_cpu_cycles();
  test_machine_cycles();
  test_machine_watch();
  test_machine_deadlines();
  test_machine_run_field();
  test_machine_run_budget();
  test_machine_run_spu();
  test_machine_host_clock();
  test_spu_idle_observable_events();
  test_spu_active_scheduled();
  test_machine_host_audio_spu_irq();
  test_machine_run_dma();
  test_machine_run_watch();
  test_machine_run_immediate();
  test_timer_deadlines();
  test_gpu_deadlines();
  test_machine_scheduled_timer_materialize();
  test_machine_scheduled_timers_differential();
  test_machine_scheduled_gpu_wakes();
  test_machine_scheduled_sio0();
  test_cdrom_deadlines();
  test_machine_scheduled_cdrom();
  test_machine_scheduled_integration();
  test_block_build();
  test_block_differential();
  test_block_memory_differential();
  test_block_opcode_differential();
#if SLOP_ENABLE_JIT
  test_jit_branch_differential();
  test_jit_r0_differential();
  test_jit_hot_threshold();
  test_jit_generation_flush();
  test_debugger_write_invalidates_jit();
  test_jit_span_reclaim_churn();
  test_jit_fastmem_patch();
  test_jit_fastmem_faults();
  test_scratchpad_fastmem();
  test_jit_slow_access_continuation();
  test_jit_many_slow_pcs();
  test_jit_selective_invalidation();
  test_jit_chain_compiles_successor();
  test_jit_chain_interrupt_boundary();
  test_jit_fastmem_single_step();
  test_jit_memory_differential();
  test_jit_unaligned_differential();
  test_jit_isolated_mode();
  test_jit_exception_differential();
  test_jit_overflow_differential();
  test_jit_block_differential();
  test_jit_chain_differential();
  test_jit_two_way_chain_differential();
  test_jit_helper_chain_differential();
  test_jit_muldiv_differential();
  test_jit_cop0_differential();
  test_jit_mixed_codegen_differential();
  test_bios_block_differential();
#endif
  test_low_ram_block_invalidation();
  test_jit_low_ram_tracking();
  test_jit_compiled_block_list_flush();
  test_cpu_state_differential();
  test_load_delay_modes();
  test_block_entry_interrupt_epc();
  test_block_flush();
  test_dma_write_invalidates_code_cache();
  test_muldiv_cycles();
  test_gte_cycles();
  test_load_completes_on_interrupt();
  test_disc_msf();
  test_disc_cue();
  test_disc_title_serial();
  test_mdec_registers();
  test_mdec_flat_macroblock();
  test_mdec_golden_output();
  test_mdec_incremental_decode();
  test_mdec_dma();
  test_mdec_dma_out_waits();
  test_disc_sector();
  test_disc_position_region();
  test_region_from_exe();
  test_region_from_bios();
  test_cdrom_registers();
  test_cdrom_causes();
  test_cdrom_pickup_delay();
  test_cdrom_inert();
  test_cdrom_commands();
  test_cdrom_seek_location();
  test_cdrom_toc();
  test_cdrom_drive_state();
  test_cdrom_command_edges();
  test_cdrom_getid();
  test_cdrom_read();
  test_cdrom_data_window();
  test_cdrom_xa_filter();
  test_cdrom_xa_decode();
  test_cdrom_xa_burst_consumption();
  test_cdrom_xa_queue_overflow();
  test_cdrom_xa_queue_clear();
  test_cdrom_dma();
  test_cdda_playback();
  test_cdrom_play_report();
  test_spu_cd_audio();
  test_spu_block_differential();
  test_spu_transfer_bulk();
  test_cdrom_cdda_render();
  test_raster_arithmetic();
  test_raster_differential();
  test_file_map();
  test_sio0_registers();
  test_memory_card_format();
  test_memory_card_image();
  test_memory_card_protocol();
  test_trace_dev();
  test_rsp_codec();
  test_sockets();
  test_mips_disasm();
  test_agent_protocol();
  test_debug_server_layout();
  test_debug_state_regions();
  test_debug_state_mirrors();
  test_debug_state_buffers();
  test_debug_state_dirty();
  test_debug_state_decode();
  test_debug_state_exclusions();
  test_debug_state_snapshots();
  test_debug_state_passive();
  test_debug_state_integration();
  test_debug_state();
  test_log();
  std::println("slopstation_base: ok");
  return 0;
}
