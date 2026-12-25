#include "bus.h"

#include "block_cache.h"
#include "guest_window.h"

enum : u32 {
  BUS_SEGMENT_MASK = 0xE0000000u,
  BUS_KSEG0_BASE = 0x80000000u,
  BUS_KSEG1_BASE = 0xA0000000u,
  BUS_KSEG2_BASE = 0xC0000000u,
  BUS_PHYSICAL_MASK = 0x1FFFFFFFu,
  BUS_CACHE_CONTROL_ADDRESS = 0xFFFE0130u,
  BUS_CACHE_CONTROL_REGION_BASE = 0xFFFE0000u,
  BUS_CACHE_CONTROL_REGION_SIZE = 0x1000u,
  // ps1_docs/system/memorymap.md: on-die I/O block and its subregions.
  BUS_IO_REGION_BASE = 0x1F801000u,
  BUS_IO_REGION_SIZE = 0x1000u,
  BUS_DMA_REGISTER_BASE = 0x1F801080u,
  BUS_DMA_REGISTER_SIZE = 0x80u,
  BUS_SPU_REGISTER_BASE = 0x1F801C00u,
  BUS_SPU_REGISTER_SIZE = 0x200u,
  BUS_SCRATCHPAD_CYCLES = 1u,
  BUS_IO_CYCLES = 5u,
  BUS_CACHE_CONTROL_CYCLES = 5u,
  BUS_RAM_CYCLES = 7u,
  BUS_DEFAULT_CYCLES = 7u,
  BUS_DEFAULT_BIOS_CYCLES = 27u,
  BUS_WORD_ALIGNMENT_MASK = 3u,
};

static bool is_kseg1(u32 addr) {
  return (addr & BUS_SEGMENT_MASK) == BUS_KSEG1_BASE;
}

// The scratchpad has no KSEG1 address. ps1_docs/system/memorymap.md
static bool is_scratchpad_paddr(u32 paddr, bool kseg1) {
  return !kseg1 && paddr >= BUS_SCRATCH_BASE &&
         paddr < BUS_SCRATCH_BASE + BUS_SCRATCH_SIZE;
}

// Segment aliases share the physical map. The window maps all three so a guest
// virtual address is always the host offset. ps1_docs/system/memorymap.md
static u32 const SEGMENT_BASES[] = {BUS_RAM_BASE, BUS_KSEG0_BASE,
                                    BUS_KSEG1_BASE};

static u32 page_index(u32 addr) { return addr >> BUS_PAGE_SHIFT; }

static u32 page_offset(u32 addr) { return addr & BUS_PAGE_MASK; }

static Region* find_region(Bus* bus, u32 paddr) {
  for (iz i = 0; i < bus->io_count; i++) {
    Region* region = &bus->io[i];
    if (paddr >= region->base && paddr < region->base + region->size) {
      return region;
    }
  }
  return nullptr;
}

// A region that shares a page with a mapped RAM or BIOS page would be served by
// the fast path instead of its handler. Reject that at registration time.
static bool overlaps_fast_page(Bus* bus, u32 paddr, u32 size) {
  u32 first = page_index(paddr);
  u32 last = page_index(paddr + size - 1);
  for (u32 i = first; i <= last; i++) {
    if (bus->read_page[i] || bus->write_page[i]) {
      return true;
    }
  }
  return false;
}

static bool region_overlaps_fast_page(Bus* bus, u32 base, u32 size) {
  for (iz i = 0; i < countof(SEGMENT_BASES); i++) {
    if (overlaps_fast_page(bus, SEGMENT_BASES[i] + base, size)) {
      return true;
    }
  }
  return false;
}

static void map_costs(Bus* bus, u32 vbase, u32 size, u8 cost) {
  u32 first = page_index(vbase);
  u32 count = (size + BUS_PAGE_MASK) >> BUS_PAGE_SHIFT;
  for (u32 i = 0; i < count && first + i < BUS_PAGE_COUNT; i++) {
    bus->page_cycles[first + i] = cost;
  }
}

static u32 bios_mapped_span(Bus const* bus) {
  return bus->bios_mirror_enabled ? (BUS_BIOS_MIRROR_END - BUS_BIOS_BASE)
                                  : BUS_BIOS_SIZE;
}

// Updates only the BIOS ROM cost entries in the virtual-address cost table.
// BIOS mirrors never overlap RAM or I/O cost pages, so a BIOS cycle change
// does not need to clear and rebuild the whole table.
static void bus_map_bios_costs(Bus* bus) {
  u32 const bios_span = bios_mapped_span(bus);
  for (iz i = 0; i < countof(SEGMENT_BASES); i++) {
    map_costs(bus, SEGMENT_BASES[i] + BUS_BIOS_BASE, bios_span,
              bus->bios_cycles);
  }
}

// The cost table is indexed by virtual address; the scratchpad and the I/O
// block share the 1F80h page, so the 1 KiB scratchpad is special-cased in
// bus_data_cycles.
static void bus_rebuild_costs(Bus* bus) {
  for (iz i = 0; i < countof(SEGMENT_BASES); i++) {
    u32 base = SEGMENT_BASES[i];
    map_costs(bus, base + BUS_RAM_BASE, bus->ram_mirror_size, BUS_RAM_CYCLES);
    // The on-die I/O and DEV8 regions share the 1F80h page; the I/O cost
    // governs the page and the scratchpad is special-cased by address.
    map_costs(bus, base + BUS_IO_REGION_BASE, BUS_IO_REGION_SIZE,
              BUS_IO_CYCLES);
  }
  bus_map_bios_costs(bus);

  // Cache-control registers at FFFE0000h.
  map_costs(bus, BUS_CACHE_CONTROL_REGION_BASE, BUS_CACHE_CONTROL_REGION_SIZE,
            BUS_CACHE_CONTROL_CYCLES);
}

// Applies read-only protection to the first 64 KiB of every active 2 MiB RAM
// mirror chunk and alias (or restores read-write access). The shared RAM
// backing makes one protection cover physical low RAM through every slot.
static bool bus_apply_low_ram_protection(Bus* bus, bool protect) {
  DCHECK(bus);
  if (!bus->window || !bus->fastmem_base) {
    return false;
  }
  GuestWindowAccess const access =
      protect ? GuestWindowAccess::Read : GuestWindowAccess::ReadWrite;
  for (iz i = 0; i < countof(SEGMENT_BASES); i++) {
    u32 const base = SEGMENT_BASES[i];
    for (u32 chunk = 0; chunk < bus->ram_mirror_size; chunk += BUS_RAM_SIZE) {
      if (!guest_window_protect(bus->window, base + chunk, BUS_LOW_RAM_SIZE,
                                access)) {
        return false;
      }
    }
  }
  return true;
}

enum : u32 { BUS_LOW_RAM_GUARDS = 16 };
static thread_local Bus* t_low_ram_guards[BUS_LOW_RAM_GUARDS];
static thread_local u32 t_low_ram_guard_count;

static bool bus_low_ram_registry_add(Bus* bus) {
  for (u32 i = 0; i < t_low_ram_guard_count; i++) {
    if (t_low_ram_guards[i] == bus) {
      return true;
    }
  }
  if (t_low_ram_guard_count >= BUS_LOW_RAM_GUARDS) {
    return false;
  }
  t_low_ram_guards[t_low_ram_guard_count++] = bus;
  return true;
}

static void bus_low_ram_registry_remove(Bus* bus) {
  for (u32 i = 0; i < t_low_ram_guard_count; i++) {
    if (t_low_ram_guards[i] == bus) {
      t_low_ram_guards[i] = t_low_ram_guards[--t_low_ram_guard_count];
      t_low_ram_guards[t_low_ram_guard_count] = nullptr;
      return;
    }
  }
}

static void bus_low_ram_drop_protection(Bus* bus, bool mark_dirty) {
  (void)bus_apply_low_ram_protection(bus, false);
  bus->low_ram_protected = false;
  if (mark_dirty) {
    bus->low_ram_dirty = true;
  }
  bus_low_ram_registry_remove(bus);
}

static void bus_low_ram_release_internal(Bus* bus) {
  if (!bus) {
    return;
  }
  if (bus->low_ram_protected) {
    bus_low_ram_drop_protection(bus, false);
    return;
  }
  bus_low_ram_registry_remove(bus);
}

bool bus_low_ram_protect(Bus* bus) {
  DCHECK(bus);
  if (!bus->window || !bus->fastmem_base || bus->low_ram_dirty) {
    return false;
  }
  if (bus->low_ram_protected) {
    return true;
  }
  if (!bus_low_ram_registry_add(bus)) {
    return false;
  }
  if (!bus_apply_low_ram_protection(bus, true)) {
    bus_low_ram_drop_protection(bus, false);
    return false;
  }
  bus->low_ram_protected = true;
  return true;
}

void bus_low_ram_release(Bus* bus) { bus_low_ram_release_internal(bus); }

void bus_low_ram_forget(Bus* bus) { bus_low_ram_release_internal(bus); }

static bool is_ram_segment(u32 segment) {
  // KUSEG, KSEG0, KSEG1. ps1_docs/system/memorymap.md
  return segment == 0u || segment == 4u || segment == 5u;
}

bool bus_low_ram_handle_fault(u8* fault_address) {
  if (fault_address == nullptr) {
    return false;
  }
  for (u32 i = 0; i < t_low_ram_guard_count; i++) {
    Bus* bus = t_low_ram_guards[i];
    if (bus == nullptr || !bus->low_ram_protected || bus->low_ram_dirty ||
        bus->window == nullptr || bus->fastmem_base == nullptr) {
      continue;
    }
    GuestWindow* window = bus->window;
    if (fault_address < window->base ||
        fault_address >= window->base + window->size) {
      continue;
    }
    uz const guest_offset = (uz)(fault_address - window->base);
    u32 const segment = (u32)(guest_offset >> 29);
    if (!is_ram_segment(segment)) {
      continue;
    }
    u32 const offset = (u32)guest_offset & BUS_PHYSICAL_MASK;
    if (offset >= bus->ram_mirror_size) {
      continue;
    }
    u32 const physical = offset & (BUS_RAM_SIZE - 1u);
    if (physical >= BUS_LOW_RAM_SIZE) {
      continue;
    }
    bus->low_ram_protected = false;
    bus->low_ram_dirty = true;
    bus->low_ram_generation++;
    bus_low_ram_registry_remove(bus);
    (void)bus_apply_low_ram_protection(bus, false);
    if (bus->cache != nullptr) {
      code_cache_note_low_ram_write(bus->cache, bus, physical);
    }
    return true;
  }
  return false;
}

// Keep the window's protection in step with the LUT. RAM aliases above the
// current DRAM_CTRL mirror and the BIOS mirror span when DEV2 is small become
// guard pages, so a direct access faults instead of seeing retired bytes.
// ps1_docs/system/memorycontrol.md
static void bus_sync_window(Bus* bus) {
  GuestWindow* window = bus->window;
  if (!window) {
    return;
  }
  u32 const bios_span = bios_mapped_span(bus);
  if (bus->window_ram_span == bus->ram_mirror_size &&
      bus->window_bios_span == bios_span) {
    return;
  }

  for (iz i = 0; i < countof(SEGMENT_BASES); i++) {
    u32 base = SEGMENT_BASES[i];
    for (u32 offset = 0; offset < BUS_RAM_MIRROR_MAX;
         offset += BUS_RAM_MIRROR_MIN) {
      GuestWindowAccess access = offset < bus->ram_mirror_size
                                     ? GuestWindowAccess::ReadWrite
                                     : GuestWindowAccess::None;
      CHECK(guest_window_protect(window, base + offset, BUS_RAM_MIRROR_MIN,
                                 access));
    }
    for (u32 offset = 0; offset < BUS_BIOS_MIRROR_END - BUS_BIOS_BASE;
         offset += BUS_BIOS_SIZE) {
      GuestWindowAccess access = offset < bios_span ? GuestWindowAccess::Read
                                                    : GuestWindowAccess::None;
      CHECK(guest_window_protect(window, base + BUS_BIOS_BASE + offset,
                                 BUS_BIOS_SIZE, access));
    }
  }
  if (bus->low_ram_protected && !bus->low_ram_dirty) {
    if (!bus_apply_low_ram_protection(bus, true)) {
      bus_low_ram_drop_protection(bus, true);
    }
  }
  bus->window_ram_span = bus->ram_mirror_size;
  bus->window_bios_span = bios_span;
}

static void clear_page_entry(Bus* bus, u32 index) {
  bus->read_page[index] = nullptr;
  bus->write_page[index] = nullptr;
  bus->page_cycles[index] = 0;
}

// Updates the RAM mirror pages and their cost entries in place. Only pages up
// to the maximum mirror span need clearing or remapping; I/O costs and the
// rest of the virtual-address table stay untouched.
static void update_ram_mirror_pages(Bus* bus) {
  u32 const mapped_pages = bus->ram_mirror_size >> BUS_PAGE_SHIFT;
  u32 const max_pages = BUS_RAM_MIRROR_MAX >> BUS_PAGE_SHIFT;
  for (iz i = 0; i < countof(SEGMENT_BASES); i++) {
    u32 const first = page_index(SEGMENT_BASES[i] + BUS_RAM_BASE);
    for (u32 page = 0; page < max_pages; page++) {
      u32 const index = first + page;
      if (page < mapped_pages) {
        u8* host = bus->ram + ((page << BUS_PAGE_SHIFT) & (BUS_RAM_SIZE - 1u));
        bus->read_page[index] = host;
        bus->write_page[index] = host;
        bus->page_cycles[index] = BUS_RAM_CYCLES;
      } else {
        clear_page_entry(bus, index);
      }
    }
  }
}

// Updates the BIOS ROM and discard-write mappings and their cost entries in
// place for both the 512 KiB window and the 4 MiB mirror span.
static void update_bios_mirror_pages(Bus* bus) {
  u32 const max_pages = (BUS_BIOS_MIRROR_END - BUS_BIOS_BASE) >> BUS_PAGE_SHIFT;
  u32 const mapped_pages = bios_mapped_span(bus) >> BUS_PAGE_SHIFT;
  for (iz i = 0; i < countof(SEGMENT_BASES); i++) {
    u32 const first = page_index(SEGMENT_BASES[i] + BUS_BIOS_BASE);
    for (u32 page = 0; page < max_pages; page++) {
      u32 const index = first + page;
      if (page < mapped_pages) {
        bus->read_page[index] =
            bus->bios + ((page << BUS_PAGE_SHIFT) & (BUS_BIOS_SIZE - 1u));
        bus->write_page[index] = bus->discard_page;
        bus->page_cycles[index] = bus->bios_cycles;
      } else {
        clear_page_entry(bus, index);
      }
    }
  }
}

// Invariant: mapping changes reach here only between guest execution
// (init/reset) or from a device store, which ends the current block via
// bus->immediate before any successor block can be entered.
// Generated chain code revalidates map_generation at block boundaries as a
// backstop, so compiled code built under an older mapping is never entered.
static void bus_rebuild_pages(Bus* bus) {
  bus->map_generation++;
  bus->code_generation++;

  // The BIOS mirror covers the last 4 MiB of the 512 MiB region
  // (ps1_docs/system/memorymap.md).
  update_ram_mirror_pages(bus);
  update_bios_mirror_pages(bus);

  DCHECK(bus->read_page[page_index(BUS_RAM_BASE)] == bus->ram);
  DCHECK(bus->read_page[page_index(SEGMENT_BASES[2] + BUS_RAM_BASE)] ==
         bus->ram);
  DCHECK(bus->read_page[page_index(BUS_SCRATCH_BASE)] == nullptr);
  DCHECK(bus->read_page[page_index(SEGMENT_BASES[2] + BUS_SCRATCH_BASE)] ==
         nullptr);
  DCHECK(bus->read_page[page_index(BUS_IO_REGION_BASE)] == nullptr);

  bus_sync_window(bus);
  bus_rebuild_costs(bus);
}

void bus_init(Bus* bus, Arena* arena, u8* ram, u8* bios, u8* scratch,
              GuestWindow* window) {
  CHECK(bus);
  CHECK(arena);
  CHECK(ram);
  CHECK(bios);
  CHECK(scratch);
  mem_zero(bus, (iz)sizeof(*bus));
  bus->ram = ram;
  bus->bios = bios;
  bus->scratch = scratch;
  bus->window = window;
  bus->fastmem_base = window ? window->base : nullptr;
  // Zero the lookup and cost tables once here; mapping updates overwrite
  // every entry that can ever be mapped, so rebuilds leave unmapped entries 0.
  bus->read_page = push_array(arena, u8*, BUS_PAGE_COUNT);
  bus->write_page = push_array(arena, u8*, BUS_PAGE_COUNT);
  bus->page_cycles = push_array(arena, u8, BUS_PAGE_COUNT);
  // BIOS stores are swallowed into this page; its bytes are never read.
  bus->discard_page = push_array_no_zero(arena, u8, BUS_PAGE_SIZE);
  bus_reset(bus);
}

void bus_reset(Bus* bus) {
  DCHECK(bus);
  bus_low_ram_release_internal(bus);
  bus->low_ram_generation = 0;
  bus->low_ram_dirty = false;
  bus->fault = false;
  bus->ram_mirror_size = BUS_RAM_MIRROR_SIZE;
  bus->bios_mirror_enabled = false;
  bus->bios_cycles = BUS_DEFAULT_BIOS_CYCLES;
  bus->cache_control = 0;
  bus_rebuild_pages(bus);
}

bool bus_register(Bus* bus, u32 base, u32 size, BusReadFn read,
                  BusWriteFn write, void* ctx, RegionKind kind,
                  bool immediate_write) {
  CHECK(bus);
  CHECK(read);
  CHECK(write);
  CHECK(!region_overlaps_fast_page(bus, base, size));
  if (bus->io_count >= (iz)countof(bus->io)) {
    return false;
  }
  Region* region = &bus->io[bus->io_count++];
  region->base = base;
  region->size = size;
  region->read = read;
  region->write = write;
  region->ctx = ctx;
  region->kind = kind;
  region->immediate_write = immediate_write;
  return true;
}

static void bus_note_mirror_change(Bus* bus) {
  bus->map_generation++;
  bus->code_generation++;
  bus->low_ram_dirty = false;
}

void bus_set_ram_mirror(Bus* bus, bool enabled) {
  bus_set_ram_mirror_size(bus, enabled ? BUS_RAM_MIRROR_SIZE : BUS_RAM_SIZE);
}

void bus_set_ram_mirror_size(Bus* bus, u32 size) {
  CHECK(bus);
  if (size < BUS_RAM_MIRROR_MIN) {
    size = BUS_RAM_MIRROR_MIN;
  } else if (size > BUS_RAM_MIRROR_MAX) {
    size = BUS_RAM_MIRROR_MAX;
  }
  // The LUT rebuilds at 64 KiB page granularity while window protections
  // toggle in 1 MiB chunks; the DRAM_CTRL field only selects multiples of
  // BUS_RAM_MIRROR_MIN, and both sides must agree on the extent.
  // ps1_docs/system/memorycontrol.md
  CHECK(size % BUS_RAM_MIRROR_MIN == 0);
  if (size == bus->ram_mirror_size) {
    return;
  }
  bus->ram_mirror_size = size;
  bus_note_mirror_change(bus);
  update_ram_mirror_pages(bus);
  bus_sync_window(bus);
}

void bus_set_bios_mirror(Bus* bus, bool enabled) {
  if (enabled == bus->bios_mirror_enabled) {
    return;
  }
  bus->bios_mirror_enabled = enabled;
  bus_note_mirror_change(bus);
  update_bios_mirror_pages(bus);
  bus_sync_window(bus);
}

bool bus_is_cached(u32 addr) { return addr < BUS_KSEG1_BASE; }

u32 bus_data_cycles(Bus const* bus, u32 addr) {
  DCHECK(bus);
  u32 paddr = addr & BUS_PHYSICAL_MASK;
  if (is_scratchpad_paddr(paddr, is_kseg1(addr))) {
    return BUS_SCRATCHPAD_CYCLES;
  }
  u8 cost = bus->page_cycles[page_index(addr)];
  return cost ? cost : BUS_DEFAULT_CYCLES;
}

u32 bus_fetch_cycles(Bus const* bus, u32 addr) {
  return bus_is_cached(addr) ? 1u : bus_data_cycles(bus, addr);
}

void bus_set_bios_cycles(Bus* bus, u8 cycles) {
  CHECK(bus);
  if (bus->bios_cycles == cycles) {
    return;
  }
  bus->bios_cycles = cycles;
  // Cycle costs are re-read at runtime by direct BIOS accesses, and the
  // code-generation word revalidation restamps fetch costs; the mapping
  // itself does not change, so compiled code and patches survive.
  bus->code_generation++;
  bus_map_bios_costs(bus);
}

template <u32 Width>
static u32 load_value(u8 const* p) {
  if constexpr (Width == 1) {
    return p[0];
  } else if constexpr (Width == 2) {
    u16 value;
    mem_copy(&value, p, (iz)sizeof(value));
    return value;
  } else {
    u32 value;
    mem_copy(&value, p, (iz)sizeof(value));
    return value;
  }
}

template <u32 Width>
static void store_value(u8* p, u32 value) {
  if constexpr (Width == 1) {
    p[0] = (u8)value;
  } else if constexpr (Width == 2) {
    u16 half = (u16)value;
    mem_copy(p, &half, (iz)sizeof(half));
  } else {
    mem_copy(p, &value, (iz)sizeof(value));
  }
}

template <u32 Width>
static u32 bus_read_slow(Bus* bus, u32 addr) {
  if (addr >= BUS_CACHE_CONTROL_ADDRESS &&
      addr < BUS_CACHE_CONTROL_ADDRESS + 4u) {
    u32 const shift = (addr & 3u) * 8u;
    return (bus->cache_control >> shift) & width_mask(Width);
  }
  if (addr >= BUS_KSEG2_BASE) {
    bus->fault = true;
    return 0;
  }

  u32 paddr = addr & BUS_PHYSICAL_MASK;
  bool kseg1 = is_kseg1(addr);

  // The scratchpad is data-only and has no KSEG1 address
  // (ps1_docs/system/memorymap.md).
  if (is_scratchpad_paddr(paddr, kseg1)) {
    return load_value<Width>(bus->scratch + (paddr - BUS_SCRATCH_BASE));
  }

  Region* region = find_region(bus, paddr);
  if (region) {
    return region->read(region->ctx, paddr - region->base, Width);
  }

  bus->fault = true;
  return 0;
}

template <u32 Width>
static u32 bus_read(Bus* bus, u32 addr) {
  bus->fault = false;
  u8* page = bus->read_page[page_index(addr)];
  if (page) [[likely]] {
    DCHECK((addr & (Width - 1u)) == 0);
    return load_value<Width>(page + page_offset(addr));
  }
  return bus_read_slow<Width>(bus, addr);
}

static bool is_fetchable_device_paddr(u32 paddr) {
  // The PS1 permits instruction fetch from SPU and DMA register space.
  bool const spu = paddr >= BUS_SPU_REGISTER_BASE &&
                   paddr < BUS_SPU_REGISTER_BASE + BUS_SPU_REGISTER_SIZE;
  bool const dma = paddr >= BUS_DMA_REGISTER_BASE &&
                   paddr < BUS_DMA_REGISTER_BASE + BUS_DMA_REGISTER_SIZE;
  return spu || dma;
}

static u32 bus_fetch_slow(Bus* bus, u32 addr) {
  // The PS1 permits instruction fetch from SPU and DMA register space, but not
  // from the scratchpad, MDEC, or interrupt control.
  if (addr < BUS_KSEG2_BASE &&
      is_fetchable_device_paddr(addr & BUS_PHYSICAL_MASK)) {
    return bus_read_slow<4>(bus, addr);
  }
  bus->fault = true;
  return 0;
}

static void dispatch_write(Region* region, u32 paddr, u32 value, u32 width) {
  u32 offset = paddr - region->base;
  switch (region->kind) {
  case RegionKind::OnDie:
    region->write(region->ctx, offset, value << ((paddr & 3u) * 8u), 4);
    break;
  case RegionKind::Sbus16:
    if (width == 4) {
      region->write(region->ctx, offset, value & 0xFFFFu, 2);
      region->write(region->ctx, offset + 2, value >> 16, 2);
    } else {
      region->write(region->ctx, offset, value & width_mask(width), width);
    }
    break;
  case RegionKind::Sbus8:
    for (u32 i = 0; i < width; i++) {
      region->write(region->ctx, offset + i, (value >> (i * 8u)) & 0xFFu, 1);
    }
    break;
  }
}

template <u32 Width>
static void bus_write_slow(Bus* bus, u32 addr, u32 value) {
  if (addr >= BUS_CACHE_CONTROL_ADDRESS &&
      addr < BUS_CACHE_CONTROL_ADDRESS + 4u) {
    // FlushCache writes the cache-control register; treat the write as the
    // guest's code-coherency point.
    // ps1_docs/kernelbios/file-execute-and-flush-cache.md
    bus->cache_control = value << ((addr & 3u) * 8u);
    bus->code_generation++;
    bus->immediate = true;
    return;
  }
  if (addr >= BUS_KSEG2_BASE) {
    bus->fault = true;
    return;
  }

  u32 paddr = addr & BUS_PHYSICAL_MASK;
  bool kseg1 = is_kseg1(addr);

  if (is_scratchpad_paddr(paddr, kseg1)) {
    store_value<Width>(bus->scratch + (paddr - BUS_SCRATCH_BASE), value);
    return;
  }

  Region* region = find_region(bus, paddr);
  if (region) {
    // Most devices can change state the next instruction polls, so their
    // writes stop the block for the scheduler service pass. The GPU handler
    // updates its own latched IRQ state and leaves immediate clear unless a
    // new interrupt line or an active trace requires the boundary.
    if (region->immediate_write) {
      bus->immediate = true;
    }
    dispatch_write(region, paddr, value, Width);
    return;
  }

  bus->fault = true;
}

template <u32 Width>
static void bus_write(Bus* bus, u32 addr, u32 value) {
  bus->fault = false;
  u8* page = bus->write_page[page_index(addr)];
  if (page) [[likely]] {
    DCHECK((addr & (Width - 1u)) == 0);
    store_value<Width>(page + page_offset(addr), value);
    return;
  }
  bus_write_slow<Width>(bus, addr, value);
}

u32 bus_read8(Bus* bus, u32 addr) { return bus_read<1>(bus, addr); }
u32 bus_read16(Bus* bus, u32 addr) { return bus_read<2>(bus, addr); }
u32 bus_read32(Bus* bus, u32 addr) { return bus_read<4>(bus, addr); }

u32 bus_fetch32(Bus* bus, u32 addr) {
  bus->fault = false;
  u8* page = bus->read_page[page_index(addr)];
  if (page) [[likely]] {
    return load_value<4>(page + page_offset(addr));
  }
  return bus_fetch_slow(bus, addr);
}

static bool page_in_region(u8* page, u8* base, iz size) {
  uz value = (uz)page;
  uz begin = (uz)base;
  return page != nullptr && value >= begin && value < begin + (uz)size;
}

bool bus_fetch_is_ram(Bus const* bus, u32 addr) {
  DCHECK(bus);
  if ((addr & BUS_WORD_ALIGNMENT_MASK) != 0) {
    return false;
  }
  u8* page = bus->read_page[page_index(addr)];
  if (!page_in_region(page, bus->ram, BUS_RAM_SIZE)) {
    return false;
  }

  // The kernel patches exception handlers and other low-RAM code without
  // always flushing the code cache, unlike loaded executables. Do not cache
  // the first 64 KiB of RAM through any alias.
  // ps1_docs/cpu/cpuspecifications.md
  uz offset = (uz)page - (uz)bus->ram;
  return offset >= BUS_LOW_RAM_SIZE;
}

bool bus_fetch_is_bios(Bus const* bus, u32 addr) {
  DCHECK(bus);
  if ((addr & BUS_WORD_ALIGNMENT_MASK) != 0) {
    return false;
  }
  u8* page = bus->read_page[page_index(addr)];
  return page_in_region(page, bus->bios, BUS_BIOS_SIZE);
}

bool bus_fetch_is_low_ram(Bus const* bus, u32 addr) {
  DCHECK(bus);
  if ((addr & BUS_WORD_ALIGNMENT_MASK) != 0) {
    return false;
  }
  // The first 64 KiB of RAM is exactly the first 64 KiB page.
  return bus->read_page[page_index(addr)] == bus->ram;
}

bool bus_fetch_is_cacheable(Bus const* bus, u32 addr) {
  DCHECK(bus);
  if ((addr & BUS_WORD_ALIGNMENT_MASK) != 0) {
    return false;
  }
  u8* page = bus->read_page[page_index(addr)];
  return page_in_region(page, bus->ram, BUS_RAM_SIZE) ||
         page_in_region(page, bus->bios, BUS_BIOS_SIZE);
}

u8* bus_fastmem_base(Bus const* bus) {
  DCHECK(bus);
  return bus->fastmem_base;
}

static bool is_valid_access_width(u32 width) {
  return width == 1 || width == 2 || width == 4;
}

bool bus_can_fastmem(Bus const* bus, u32 addr, u32 width, bool write) {
  DCHECK(bus);
  if (!bus->window || !bus->fastmem_base) {
    return false;
  }
  if (!is_valid_access_width(width)) {
    return false;
  }
  if ((addr & (width - 1u)) != 0) {
    return false;
  }
  // The window maps RAM aliases read-write and BIOS aliases read-only, and
  // leaves scratchpad, I/O, holes, KSEG2, inactive mirrors, and BIOS writes as
  // guards or read-only views, so containment with the requested access is the
  // whole predicate. ps1_docs/system/memorymap.md
  return guest_window_contains(bus->window, addr, width, write);
}

u32 bus_read_checked(Bus* bus, u32 addr, u32 width) {
  switch (width) {
  case 1:
    return bus_read8(bus, addr);
  case 2:
    return bus_read16(bus, addr);
  case 4:
    return bus_read32(bus, addr);
  default:
    bus->fault = true;
    return 0;
  }
}

void bus_write_checked(Bus* bus, u32 addr, u32 value, u32 width) {
  switch (width) {
  case 1:
    bus_write8(bus, addr, value);
    break;
  case 2:
    bus_write16(bus, addr, value);
    break;
  case 4:
    bus_write32(bus, addr, value);
    break;
  default:
    bus->fault = true;
    break;
  }
}

void bus_write8(Bus* bus, u32 addr, u32 value) {
  bus_write<1>(bus, addr, value);
}
void bus_write16(Bus* bus, u32 addr, u32 value) {
  bus_write<2>(bus, addr, value);
}
void bus_write32(Bus* bus, u32 addr, u32 value) {
  bus_write<4>(bus, addr, value);
}
