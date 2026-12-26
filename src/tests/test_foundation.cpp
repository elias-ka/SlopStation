#include "base.h"
#include "bios_info.h"
#include "bios_scan.h"
#include "bit_field.h"
#include "guest_window.h"
#include "machine.h"
#include "md5.h"
#include "options.h"
#include "settings.h"
#include "sideload.h"
#include "test_support.h"

#include <cstdio>
#include <cstring>
#include <print>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

void test_str() {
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

void test_bit_field() {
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
void test_arena() {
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

void test_defer() {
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

void test_path_stem() {
  check(path_stem("CPUADDU.exe") == "CPUADDU", "stem bare");
  check(path_stem("roms/tests/CPUADDU.exe") == "CPUADDU", "stem slash");
  check(path_stem("C:\\games\\Crash.exe") == "Crash", "stem backslash");
  check(path_stem("noext") == "noext", "stem no extension");
  check(path_stem("") == "", "stem empty");
  check(path_stem("dir/") == "", "stem trailing separator");
}
void test_gpu_display_start_x() {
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

void test_machine_fastmem_fallback() {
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
void test_guest_window_teardown_releases_reservation() {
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

void test_sideload_mirror_window() {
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
void test_settings_vsync() {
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
  check(std::remove(str_to_cstr(arena, path)) == 0, "vsync settings removed");
  check(!loaded.vsync, "stored vsync off survives a restart");
  check(str_compare(loaded.controller[0], saved.controller[0]) == 0,
        "stored port 1 controller identity survives a restart");
  check(str_compare(loaded.controller[1], saved.controller[1]) == 0,
        "stored port 2 controller identity with serial survives a restart");
  check(!loaded.rumble_enabled, "stored rumble setting survives a restart");

  Str damaged_text = "[video]\nvsync = banana\n";
  check(write_test_file(path, damaged_text), "damaged settings written");
  Options damaged{};
  settings_load(arena, path, &damaged, &recent, &warnings);
  check(std::remove(str_to_cstr(arena, path)) == 0,
        "damaged vsync settings removed");
  check(damaged.vsync, "damaged vsync value keeps the default");
  check(warnings.len > 0, "damaged vsync value warns");

  Str damaged_controller = "[controllers]\nport1 = not-a-controller\n";
  check(write_test_file(path, damaged_controller),
        "damaged controller settings written");
  Options damaged_ctrl{};
  settings_load(arena, path, &damaged_ctrl, &recent, &warnings);
  check(std::remove(str_to_cstr(arena, path)) == 0,
        "damaged controller settings removed");
  check(damaged_ctrl.controller[0].len == 0,
        "damaged controller identity keeps automatic assignment");
  check(damaged_ctrl.rumble_enabled,
        "damaged controller section keeps rumble enabled");
  check(warnings.len > 0, "damaged controller identity warns");

  arena_destroy(arena);
}

void test_settings_fast_boot() {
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
  check(std::remove(str_to_cstr(arena, path)) == 0,
        "fast boot on settings removed");
  check(loaded.fast_boot, "stored fast boot on survives a restart");

  saved.fast_boot = false;
  check(settings_save(arena, path, saved, recent, &error),
        "fast boot off settings save succeeds");
  Options loaded_off{};
  loaded_off.fast_boot = true;
  settings_load(arena, path, &loaded_off, &recent, &warnings);
  check(std::remove(str_to_cstr(arena, path)) == 0,
        "fast boot off settings removed");
  check(!loaded_off.fast_boot, "stored fast boot off survives a restart");

  Str damaged_text = "[emulation]\nfast_boot = banana\n";
  check(write_test_file(path, damaged_text),
        "damaged fast boot settings written");
  Options damaged{};
  settings_load(arena, path, &damaged, &recent, &warnings);
  check(std::remove(str_to_cstr(arena, path)) == 0,
        "damaged fast boot settings removed");
  check(!damaged.fast_boot, "damaged fast boot value keeps the default");
  check(warnings.len > 0, "damaged fast boot value warns");

  arena_destroy(arena);
}
void test_md5() {
  struct Vector {
    char const* input;
    char const* expected;
  };
  static constexpr Vector vectors[] = {
      {"", "d41d8cd98f00b204e9800998ecf8427e"},
      {"abc", "900150983cd24fb0d6963f7d28e17f72"},
      {"message digest", "f96b697d7cb7938d525a2f31aaf161d0"},
      {"abcdefghijklmnopqrstuvwxyz", "c3fcd3d76192e4007dfb496cca67e13b"},
  };
  for (Vector const& vector : vectors) {
    char hex[33];
    md5_hex(md5_hash((u8 const*)vector.input, (iz)std::strlen(vector.input)),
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
void test_known_bios_table() {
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
void test_bios_scan_directory() {
  Arena* arena = arena_create(16 << 20);
  Str a_path = "slopstation_test_bios_a.bin";
  Str b_path = "slopstation_test_bios_b.bin";
  Str small_path = "slopstation_test_bios_small.bin";
  u8* data = push_array(arena, u8, BUS_BIOS_SIZE);
  mem_zero(data, BUS_BIOS_SIZE);
  bool wrote_a = file_write(a_path, data, BUS_BIOS_SIZE);
  bool wrote_b = file_write(b_path, data, BUS_BIOS_SIZE);
  bool wrote_small = file_write(small_path, data, 16);
  if (!wrote_a || !wrote_b || !wrote_small) {
    if (wrote_a) {
      std::remove(str_to_cstr(arena, a_path));
    }
    if (wrote_b) {
      std::remove(str_to_cstr(arena, b_path));
    }
    if (wrote_small) {
      std::remove(str_to_cstr(arena, small_path));
    }
    check(false, "BIOS scan scratch files written");
  }

  BiosFileList list{};
  bios_find_in_directory(arena, ".", &list);
  bool found_a = false;
  bool found_b = false;
  bool found_small = false;
  bool paths_exist = true;
  bool sorted = true;
  for (u32 i = 0; i < list.count; i++) {
    BiosFile const& entry = list.entries[i];
    if (!file_exists(entry.path)) {
      paths_exist = false;
    }
    if (str_compare(entry.name, a_path) == 0) {
      found_a = true;
    } else if (str_compare(entry.name, b_path) == 0) {
      found_b = true;
    } else if (str_compare(entry.name, small_path) == 0) {
      found_small = true;
    }
    if (i > 0 && str_compare(list.entries[i - 1].name, entry.name) > 0) {
      sorted = false;
    }
  }

  bool beside_written = false;
  bool found_beside = false;
  bool beside_path_exists = false;
  Str exe_dir;
  if (os_executable_dir(arena, &exe_dir)) {
    Str beside_name = "slopstation_test_beside_bios.bin";
    Str beside = str_join(arena, exe_dir, beside_name);
    beside_written = file_write(beside, data, BUS_BIOS_SIZE);
    if (beside_written) {
      BiosFileList beside_list{};
      bios_find_beside_executable(arena, &beside_list);
      for (u32 i = 0; i < beside_list.count; i++) {
        if (str_compare(beside_list.entries[i].name, beside_name) == 0) {
          found_beside = true;
          if (file_exists(beside_list.entries[i].path)) {
            beside_path_exists = true;
          }
        }
      }
      check(std::remove(str_to_cstr(arena, beside)) == 0,
            "beside-executable BIOS removed");
    }
  }

  check(std::remove(str_to_cstr(arena, a_path)) == 0, "BIOS a removed");
  check(std::remove(str_to_cstr(arena, b_path)) == 0, "BIOS b removed");
  check(std::remove(str_to_cstr(arena, small_path)) == 0,
        "small non-BIOS removed");
  check(paths_exist, "found BIOS path exists");
  check(sorted, "BIOS candidates sorted by name");
  check(found_a && found_b, "512 KiB files found beside the directory scan");
  check(!found_small, "non-512 KiB file ignored");
  check(beside_written, "512 KiB BIOS beside executable written");
  check(found_beside, "512 KiB file beside executable found");
  check(beside_path_exists, "beside-executable BIOS path exists");
  arena_destroy(arena);
}
void test_fast_boot_options() {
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
void test_guest_window_layout() {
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
    auto read_faults = [bus](u32 addr) {
      bus->fault = false;
      (void)bus_read32(bus, addr);
      return bus->fault;
    };
    check(read_faults(0x20000000u), "checked KUSEG hole faults");
    check(read_faults(0xC0000000u), "checked KSEG2 faults");
    check(read_faults(0xBF800000u), "checked KSEG1 scratch faults");
    check(read_faults(0x1F800400u), "checked scratch tail faults");
  }
  arena_destroy(arena);
}
void test_bus_fastmem_surface() {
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
void test_guest_window_mirrors() {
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
void test_fastmem_coherence() {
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
  check_mode(bus_read32(bus, INTERRUPTS_BASE) == 0, fastmem, "I/O read");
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

void test_memory_map() {
  test_memory_map_mode(false);
  test_memory_map_mode(true);
}
void test_machine_lifetime() {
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

void test_guest_window() {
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
void test_bus_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  check(bus_data_cycles(&machine->bus, 0x00100000) == 7, "ram data cycles");
  check(bus_data_cycles(&machine->bus, 0x80100000) == 7,
        "kseg0 ram data cycles");
  check(bus_data_cycles(&machine->bus, 0xA0100000) == 7,
        "kseg1 ram data cycles");
  check(bus_data_cycles(&machine->bus, 0x1F800000) == 1,
        "scratchpad data cycles");
  check(bus_data_cycles(&machine->bus, INTERRUPTS_BASE) == 5,
        "on-die data cycles");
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
            bus_data_cycles(&machine->bus, INTERRUPTS_BASE) == 5,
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
void test_bus_dram_ctrl() {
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
void test_bus_generation() {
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
  check(bus->code_generation == generation, "GPU write keeps code generation");
  check(!bus->immediate, "GPU write keeps block running");

  generation = bus->code_generation;
  bus->immediate = false;
  bus_write32(bus, TIMERS_BASE, 0);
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
