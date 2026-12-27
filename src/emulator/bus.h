#pragma once

#include "base.h"

enum : u32 {
  BUS_PHYSICAL_MASK = 0x1FFFFFFFu,
  BUS_RAM_BASE = 0x00000000,
  BUS_RAM_SIZE = 0x200000,
  BUS_RAM_MIRROR_SIZE = 0x800000,
  BUS_RAM_MIRROR_MIN = 0x100000,
  BUS_RAM_MIRROR_MAX = 0x1000000,
  BUS_SCRATCH_BASE = 0x1F800000,
  BUS_SCRATCH_SIZE = 0x400,
  // Kernel patches the first 64 KiB of main RAM without flushing the code
  // cache; cached blocks there revalidate their instruction words on entry.
  BUS_LOW_RAM_SIZE = 0x10000,
  BUS_BIOS_BASE = 0x1FC00000,
  BUS_BIOS_SIZE = 0x80000,
  BUS_BIOS_MIRROR_END = 0x20000000,
  // ps1_docs/system/memorymap.md: on-die I/O block.
  BUS_IO_REGION_BASE = 0x1F801000u,
  BUS_IO_REGION_SIZE = 0x1000u,
  // CPU data-cycle cost of a main-RAM access. ps1_docs/cpu/cpuspecifications.md
  BUS_RAM_CYCLES = 7u,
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
struct CodeCache;

using BusReadFn = u32 (*)(void* ctx, u32 offset, u32 width);
using BusWriteFn = void (*)(void* ctx, u32 offset, u32 value, u32 width);

struct Region {
  u32 base;
  u32 size;
  BusReadFn read;
  BusWriteFn write;
  void* ctx;
  RegionKind kind;
  // True when a write must stop the block and run the scheduler service pass
  // before the next guest instruction; GPU registers update their own IRQ
  // state and can keep executing.
  bool immediate_write;
};

struct Bus {
  u8* ram;
  u8* bios;
  u8* scratch;
  GuestWindow* window;
  // Host base of the 4 GiB guest window, or null when the machine uses the
  // arena-backed buffers. Guest VA is the host offset from this base.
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
  // Low 64 KiB write tracking. While protected, all active low-RAM window
  // views are read-only and a store faults before bytes change; the fault
  // handler bumps `low_ram_generation`, drops protection, and marks dirty so
  // later lookups return to word-comparison revalidation.
  u32 low_ram_generation;
  bool low_ram_protected;
  bool low_ram_dirty;
  // Set by Machine so low-RAM invalidation can retire compiled chain entries.
  CodeCache* cache;
  bool immediate;
};

void bus_init(Bus* bus, Arena* arena, u8* ram, u8* bios, u8* scratch,
              GuestWindow* window);
void bus_reset(Bus* bus);

bool bus_register(Bus* bus, u32 base, u32 size, BusReadFn read,
                  BusWriteFn write, void* ctx, RegionKind kind,
                  bool immediate_write = true);
// Selects the size of the RAM mirror window. ps1_docs/system/memorycontrol.md,
// DRAM_CTRL bits 8-11.
void bus_set_ram_mirror_size(Bus* bus, u32 size);
void bus_set_bios_mirror(Bus* bus, bool enabled);

// CPU-side access costs. ps1_docs/cpu/cpuspecifications.md
bool bus_is_cached(u32 addr);
u32 bus_data_cycles(Bus const* bus, u32 addr);
u32 bus_fetch_cycles(Bus const* bus, u32 addr);

// True when a read from `addr` has no side effects and its observed value can
// only change through scheduler-serviced device events. Reads whose value can
// change between deadlines (such as the GPUSTAT scanline parity bit) are not
// pure. Used to decide when a tight guest poll loop can be fast-forwarded to
// the next device deadline.
bool bus_spin_read_pure(Bus const* bus, u32 addr, u32 width);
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
// low 64 KiB, which revalidates words on entry) or read-only BIOS ROM. This is
// also the JIT eligibility predicate.
bool bus_fetch_is_cacheable(Bus const* bus, u32 addr);

// True when the window maps the exact bytes and the checked bus path would not
// need a fault or device side effect. RAM accepts reads and writes; BIOS
// accepts reads only; scratch, I/O, KSEG2, the KUSEG hole, and misaligned
// accesses stay checked.
bool bus_can_fastmem(Bus const* bus, u32 addr, u32 width, bool write);

// Low-RAM write tracking for hosts with a protectable guest window. Protect
// returns true when the protected path is active (or protection is
// unavailable/dirty, in which case callers keep the checked revalidation
// path). Forget restores writable views and drops the fault registry.
bool bus_low_ram_protect(Bus* bus);
void bus_low_ram_forget(Bus* bus);
// Called from the JIT/OS write-fault path before the access retries. Returns
// true when the address belongs to a currently protected low-RAM view.
bool bus_low_ram_handle_fault(u8* fault_address);
