#pragma once

#include "base.h"

enum : u32 {
  BUS_RAM_BASE = 0x00000000,
  BUS_RAM_SIZE = 0x200000,
  BUS_RAM_MIRROR_SIZE = 0x800000,
  BUS_RAM_MIRROR_MIN = 0x100000,
  BUS_RAM_MIRROR_MAX = 0x1000000,
  BUS_SCRATCH_BASE = 0x1F800000,
  BUS_SCRATCH_SIZE = 0x400,
  // Kernel patches the first 64 KiB of main RAM without flushing the code
  // cache, so cached blocks there are invalidated by tracking stores per
  // 128-byte line instead of relying on the guest flush contract.
  BUS_LOW_RAM_SIZE = 0x10000,
  BUS_LOW_RAM_LINE_SHIFT = 7,
  BUS_LOW_RAM_LINE_SIZE = 1u << BUS_LOW_RAM_LINE_SHIFT,
  BUS_LOW_RAM_LINES = BUS_LOW_RAM_SIZE >> BUS_LOW_RAM_LINE_SHIFT,
  BUS_BIOS_BASE = 0x1FC00000,
  BUS_BIOS_SIZE = 0x80000,
  BUS_BIOS_MIRROR_END = 0x20000000,
  // Compact fastmem window: RAM mirrors start at offset 0 and BIOS mirrors
  // follow the maximum RAM span. JIT direct accesses translate guest segment
  // aliases to this physical-address layout.
  BUS_BIOS_WINDOW_BASE = BUS_RAM_MIRROR_MAX,
  BUS_IO_WINDOW_BASE =
      BUS_BIOS_WINDOW_BASE + (BUS_BIOS_MIRROR_END - BUS_BIOS_BASE),
  BUS_IO_WINDOW_SIZE = 0x1000000,
  BUS_WINDOW_SIZE = BUS_IO_WINDOW_BASE + BUS_IO_WINDOW_SIZE,
};

// Software fast path. Pages are indexed by the full virtual address, so segment
// aliases and the KSEG1-only exclusions live in the map instead of in
// per-access conditionals. 64 KiB pages cover every fast region exactly: RAM is
// 32 pages and BIOS ROM is 8.
enum : u32 {
  BUS_PAGE_SHIFT = 16,
  BUS_PAGE_SIZE = 1u << BUS_PAGE_SHIFT,
  BUS_PAGE_MASK = BUS_PAGE_SIZE - 1,
  BUS_PAGE_COUNT = 1u << (32 - BUS_PAGE_SHIFT),
};

enum class RegionKind : u8 {
  OnDie,
  Sbus8,
  Sbus16,
};

struct GuestWindow;

using BusReadFn = u32 (*)(void* ctx, u32 offset, u32 width);
using BusWriteFn = void (*)(void* ctx, u32 offset, u32 value, u32 width);

struct Region {
  u32 base;
  u32 size;
  BusReadFn read;
  BusWriteFn write;
  void* ctx;
  RegionKind kind;
};

struct Bus {
  u8* ram;
  u8* bios;
  u8* scratch;
  GuestWindow* window;
  // Host base of the compact fastmem window, or null when the machine uses
  // the arena-backed buffers. RAM is at offset 0 and BIOS mirrors follow the
  // maximum RAM span; see BUS_BIOS_WINDOW_BASE.
  u8* fastmem_base;

  // Mirror extents currently applied to the window views. Cached so a rebuild
  // that does not change the map avoids protection calls.
  u32 window_ram_span;
  u32 window_bios_span;

  // A non-null entry is the host base pointer for that 64 KiB page; null
  // routes the access to the slow path. BIOS pages appear in the write table
  // as discard_page, which swallows stores to read-only ROM.
  u8** read_page;
  u8** write_page;
  u8* page_cycles;
  u8* discard_page;
  u8 bios_cycles;
  // Bumped by every guest store (bus or DMA) that lands in low RAM. Cached
  // low-RAM blocks record the token of the lines they cover and revalidate on
  // a mismatch. ps1_docs/cpu/cpuspecifications.md
  u32 low_ram_line_generation[BUS_LOW_RAM_LINES];

  Region io[16];
  iz io_count;

  u32 ram_mirror_size;
  bool bios_mirror_enabled;
  u32 cache_control;
  bool fault;

  // Cached instruction blocks are invalidated when `code_generation`
  // changes: a guest cache flush, a machine reset, or a host load.
  // `map_generation` changes only when the RAM/BIOS views or mirrors change;
  // a pure flush can revalidate an unchanged block and keep its patched
  // fastmem callsites. Device register writes set `immediate` so the block
  // runner leaves the block and the machine can service the device effect
  // before the next block.
  u32 map_generation;
  u32 code_generation;
  bool immediate;
};

void bus_init(Bus* bus, Arena* arena, u8* ram, u8* bios, u8* scratch,
              GuestWindow* window);
void bus_reset(Bus* bus);

bool bus_register(Bus* bus, u32 base, u32 size, BusReadFn read,
                  BusWriteFn write, void* ctx, RegionKind kind);
void bus_set_ram_mirror(Bus* bus, bool enabled);
// Selects the size of the RAM mirror window. ps1_docs/system/memorycontrol.md,
// DRAM_CTRL bits 8-11.
void bus_set_ram_mirror_size(Bus* bus, u32 size);
void bus_set_bios_mirror(Bus* bus, bool enabled);

// CPU-side access costs. ps1_docs/cpu/cpuspecifications.md
bool bus_is_cached(u32 addr);
u32 bus_data_cycles(Bus const* bus, u32 addr);
u32 bus_fetch_cycles(Bus const* bus, u32 addr);
void bus_set_bios_cycles(Bus* bus, u8 cycles);

// Fast-path accesses dereference a host pointer directly. That is only valid
// because the CPU rejects misaligned data accesses before they reach the bus,
// so a multi-byte access never crosses a page, and because the host is
// little-endian like the PS1. Do not call these with a misaligned address.
u32 bus_read8(Bus* bus, u32 addr);
u32 bus_read16(Bus* bus, u32 addr);
u32 bus_read32(Bus* bus, u32 addr);

void bus_write8(Bus* bus, u32 addr, u32 value);
void bus_write16(Bus* bus, u32 addr, u32 value);
void bus_write32(Bus* bus, u32 addr, u32 value);

// Instruction fetch. Differs from a word read only on the slow path, where the
// scratchpad and other non-executable regions raise a bus fault.
u32 bus_fetch32(Bus* bus, u32 addr);

// True when the fetch address is a word-aligned main-RAM page (including the
// RAM mirror) above the kernel-patched low 64 KiB.
bool bus_fetch_is_ram(Bus const* bus, u32 addr);

// True when the fetch address is a word-aligned BIOS ROM page through any
// alias or mirror. The ROM is read-only, so these fetches are cacheable.
bool bus_fetch_is_bios(Bus const* bus, u32 addr);

// True when the fetch address is the kernel-patched first 64 KiB of main RAM.
bool bus_fetch_is_low_ram(Bus const* bus, u32 addr);

// True when the fetch address may back a cached block: main RAM (including the
// low 64 KiB, which invalidates on writes) or read-only BIOS ROM. This is also
// the JIT eligibility predicate.
bool bus_fetch_is_cacheable(Bus const* bus, u32 addr);

// Records a guest store into main RAM. Low-RAM stores advance the affected
// cache-line generation so cached blocks over patched code are revalidated.
void bus_note_ram_write(Bus* bus, u32 addr);

// Generation token over the low-RAM lines covered by a cached block.
u32 bus_low_ram_token(Bus const* bus, u32 pc, u32 count);

// Guest-window accessors. `bus_can_fastmem` is true only when the window maps
// the exact bytes and the checked path would not need a fault or device side
// effect. RAM accepts reads and writes; BIOS accepts reads only; scratch, I/O,
// KSEG2, the KUSEG hole, and misaligned accesses stay checked.
u8* bus_fastmem_base(Bus const* bus);
bool bus_can_fastmem(Bus const* bus, u32 addr, u32 width, bool write);

// Checked access for the JIT's slow stubs. These never touch the window and
// keep the existing LUT, region, and bus->fault behavior.
u32 bus_read_checked(Bus* bus, u32 addr, u32 width);
void bus_write_checked(Bus* bus, u32 addr, u32 value, u32 width);
