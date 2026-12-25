#include "jit.h"
#include "jit_encoder.h"

#include "cpu.h"
#include "guest_window.h"

#include <asmjit/x86.h>

#include "log.h"

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <signal.h>
#include <sys/ucontext.h>
#include <ucontext.h>
#endif

namespace {

namespace x86 = asmjit::x86;

static_assert(offsetof(Cpu, exception_taken) == offsetof(Cpu, delay_next) + 1,
              "Cpu delay/exception bool layout changed");

asmjit::JitRuntime& jit_runtime() {
  // Keep a writable alias for the fastmem change's patch slots.
  static asmjit::JitAllocator::CreateParams params{
      .options = asmjit::JitAllocatorOptions::kUseDualMapping,
  };
  static asmjit::JitRuntime runtime(&params);
  return runtime;
}

// One persistent direct encoder per host thread. Block compilation is not
// reentrant, and resetting the encoder reuses its byte/fixup storage without a
// per-block assembler allocation or relocation pipeline.
JitEncoder& jit_encoder_scratch() {
  static thread_local JitEncoder encoder;
  return encoder;
}

#if defined(_WIN32)
inline constexpr u32 JIT_FRAME_SIZE =
    56; // 32 shadow, 8 store arg, 8 start cycles, 8 alignment
inline constexpr u32 JIT_START_CYCLES_OFFSET = 40;
inline x86::Gp const JIT_CYCLES_REG = x86::rdi;
#else
// SysV keeps the code-cache pointer in the root frame so r15 can carry the
// cycle total across chained blocks.
inline constexpr u32 JIT_FRAME_SIZE = 32;
inline constexpr u32 JIT_START_CYCLES_OFFSET = 0;
inline constexpr u32 JIT_CACHE_STACK_OFFSET = 8;
inline x86::Gp const JIT_CYCLES_REG = x86::r15;
#endif

// Growth limits keep the packed JitSpan indices (13-bit site count, 18-bit
// site start) and fault-handler slow-PC cap representable.
inline constexpr u32 JIT_MAX_SPANS = 32768;
inline constexpr u32 JIT_MAX_SITES = 131072;
inline constexpr u32 JIT_MAX_SLOW_PCS = 4096;
inline constexpr u32 JIT_INITIAL_SPANS = 256;
inline constexpr u32 JIT_INITIAL_SITES = 1024;
inline constexpr u32 JIT_INITIAL_SLOW_PCS = 64;
inline constexpr u32 JIT_JMP_REL32_SIZE = 5;
inline constexpr u8 JIT_JMP_REL32_OPCODE = 0xE9;
inline constexpr u32 JIT_PATCH_SLOT_SIZE = JIT_JMP_REL32_SIZE;
static_assert(JIT_PATCH_SLOT_SIZE == JIT_JMP_REL32_SIZE,
              "patch slot must hold a rel32 jump");
inline constexpr u32 JIT_GUEST_GPR_COUNT = 32;
inline constexpr u32 JIT_MAX_SITE_COUNT = 0x1FFFu;
inline constexpr u32 JIT_RAS_PC_SHIFT = 2;    // sizeof(u32) == 4
inline constexpr u32 JIT_RAS_BLOCK_SHIFT = 3; // sizeof(CachedBlock*) == 8
inline constexpr u32 JIT_RAS_SLOT_MASK = JIT_RETURN_STACK_SLOTS - 1u;

// Scratchpad: KUSEG 1F800000h and its KSEG0 mirror 9F800000h, first 1 KiB.
// ps1_docs/system/memorymap.md
inline constexpr u32 JIT_SCRATCHPAD_BASE = 0x1F800000u;
inline constexpr u32 JIT_SCRATCHPAD_RANGE_MASK = 0x7FFFFC00u;
inline constexpr u32 JIT_SCRATCHPAD_OFFSET_MASK = 0x3FFu;

// BIOS is the only fastmem region that charges bus-dependent data cycles.
inline constexpr u32 JIT_BIOS_REGION_MASK = 0x1F000000u;
// RAM data costs 7 cycles; emit_common already charged the 1-cycle fetch.
inline constexpr u32 JIT_RAM_DATA_CYCLE_ADJUST = 6u;

inline constexpr u32 JIT_SLOW_PC_HASH_MUL = 0x9E3779B1u;
inline constexpr u32 JIT_LOW24_MASK = 0x00FFFFFFu;
inline constexpr u32 JIT_HIGH24_MASK = 0xFFFFFF00u;
inline constexpr u32 JIT_WORD_MERGE_SHIFT = 24;
inline constexpr u32 JIT_RETURN_LINK_REG = 31;
inline constexpr u32 JIT_MUL_FAST_CYCLES = 6;
inline constexpr u32 JIT_MUL_MEDIUM_CYCLES = 9;
inline constexpr u32 JIT_MUL_SLOW_CYCLES = 13;
inline constexpr u32 JIT_DIV_CYCLES = 36;
inline constexpr u32 JIT_MULDIV_FAST_THRESHOLD = 0x7FFu;
inline constexpr u32 JIT_MULDIV_MEDIUM_THRESHOLD = 0xFFFFFu;

// COP0/COP2 rs-field encodings used by the inlined paths.
// ps1_docs/cpu/cpuspecifications.md
inline constexpr u32 COP0_RS_MFC0 = 0;
inline constexpr u32 COP0_RS_MTC0 = 4;
inline constexpr u32 COP0_RS_CO = 16;
inline constexpr u32 COP0_FUNCT_RFE = 0x10;
inline constexpr u32 COP0_SR_MODE_MASK = 0xFu;
inline constexpr u32 COP0_SR_MODE_SHIFT = 2;
inline constexpr u32 COP2_RS_MFC2 = 0;
inline constexpr u32 COP2_RS_CFC2 = 2;
inline constexpr u32 COP2_RS_MTC2 = 4;
inline constexpr u32 COP2_RS_CTC2 = 6;
inline constexpr u32 COP2_RS_CMD = 16;

// One dynamic memory access. The fault handler matches the host PC against
// `access` and patches `slot` to jump to `stub`; the stub redoes the access on
// the checked path and jumps to the op's continuation.
struct JitCallsite {
  u32 access_offset;
  u32 slot_offset;
  u32 stub_offset;
  u32 scratch_stub_offset;
  u32 guest_pc;
  u32 is_write;
};

static_assert(sizeof(JitCallsite) == 24, "JitCallsite packing changed size");

struct JitSpan {
  u8* rx;
  u8* rw;
  u32 size;
  union {
    u32 packed;
    BitField<0, 18, u32> site_start; // 0..JIT_MAX_SITES
    BitField<18, 13, u32> site_count;
    BitField<31, 1, u32> retired;
  };
};

static_assert(sizeof(JitSpan) == 24, "JitSpan packing changed size");

struct JitContext {
  Arena* arena;
  JitSpan* spans;
  u32 span_capacity;
  u32 span_count;
  u64 compile_count;
  u64 patch_count;
  JitCallsite* sites;
  u32 site_capacity;
  u32 site_count;
  u32* slow_table;
  u32 slow_table_capacity;
  u32 slow_pc_count;
  u32 retired_count;
  bool fault_handler;
};

// The registries grow geometrically from small initial capacities so a JIT
// session only commits memory for the spans and callsites it actually
// compiles. The arena keeps old arrays until machine teardown; geometric
// growth bounds that slack below the final size.
template <typename T>
static T* jit_grow_array(Arena* arena, T* old, u32* capacity, u32 count,
                         u32 needed, u32 initial, u32 max_capacity) {
  if (needed <= *capacity) {
    return old;
  }
  u32 cap = *capacity ? *capacity * 2u : initial;
  if (cap < needed) {
    cap = needed;
  }
  if (cap > max_capacity) {
    cap = max_capacity;
  }
  T* values = push_array_no_zero(arena, T, cap);
  if (count > 0) {
    mem_copy(values, old, (iz)sizeof(T) * (iz)count);
  }
  *capacity = cap;
  return values;
}

static void jit_grow_spans(JitContext* jit, u32 needed) {
  jit->spans =
      jit_grow_array(jit->arena, jit->spans, &jit->span_capacity,
                     jit->span_count, needed, JIT_INITIAL_SPANS, JIT_MAX_SPANS);
}

static void jit_grow_sites(JitContext* jit, u32 needed) {
  jit->sites =
      jit_grow_array(jit->arena, jit->sites, &jit->site_capacity,
                     jit->site_count, needed, JIT_INITIAL_SITES, JIT_MAX_SITES);
}

// The emulation thread currently running compiled code. The process-wide
// handler uses it to reject faults from other threads or from an inactive
// machine. ps1_docs/system/memorymap.md
struct JitFaultState {
  JitContext* jit;
  u8* base;
  iz size;
  bool in_handler;
};

thread_local JitFaultState t_fault;

static u32 slow_pc_hash_slot(u32 pc, u32 capacity) {
  return (pc * JIT_SLOW_PC_HASH_MUL) & (capacity - 1u);
}

// Open-addressed entries store PC | 1; the low bit is free because guest PCs
// are word-aligned.
static u32 slow_pc_entry(u32 pc) { return pc | 1u; }

static u32 slow_pc_empty_slot(u32* table, u32 capacity, u32 pc) {
  u32 slot = slow_pc_hash_slot(pc, capacity);
  while (table[slot] != 0) {
    slot = (slot + 1u) & (capacity - 1u);
  }
  return slot;
}

// Guest PCs that have faulted through the window. A recompiled block emits the
// checked path for these instead of a fresh direct access, so a flush does not
// cause a second fault storm. Cleared when the bus mapping changes.
static bool slow_pc_contains(JitContext const* jit, u32 pc) {
  u32 const cap = jit->slow_table_capacity;
  if (jit->slow_table == nullptr || cap == 0) {
    return false;
  }
  u32 slot = slow_pc_hash_slot(pc, cap);
  u32 const tag = slow_pc_entry(pc);
  for (;;) {
    u32 entry = jit->slow_table[slot];
    if (entry == 0) {
      return false;
    }
    if (entry == tag) {
      return true;
    }
    slot = (slot + 1u) & (cap - 1u);
  }
}

static void jit_grow_slow_table(JitContext* jit, u32 needed) {
  u32 const max_capacity = JIT_MAX_SLOW_PCS * 2u;
  u64 const min_capacity = (u64)(needed + 1u) * 2u;
  if (jit->slow_table_capacity != 0 &&
      min_capacity <= (u64)jit->slow_table_capacity) {
    return;
  }
  u32 cap = jit->slow_table_capacity ? jit->slow_table_capacity * 2u
                                     : JIT_INITIAL_SLOW_PCS * 2u;
  while (min_capacity > (u64)cap && cap < max_capacity) {
    cap *= 2u;
  }
  if (cap > max_capacity) {
    cap = max_capacity;
  }
  u32* table = push_array(jit->arena, u32, cap);
  if (jit->slow_table != nullptr) {
    for (u32 i = 0; i < jit->slow_table_capacity; i++) {
      u32 entry = jit->slow_table[i];
      if (entry == 0) {
        continue;
      }
      u32 slot = slow_pc_empty_slot(table, cap, entry - 1u);
      table[slot] = entry;
    }
  }
  jit->slow_table = table;
  jit->slow_table_capacity = cap;
}

void slow_pc_mark(JitContext* jit, u32 pc) {
  if (jit->slow_pc_count >= JIT_MAX_SLOW_PCS || slow_pc_contains(jit, pc)) {
    return;
  }
  jit_grow_slow_table(jit, jit->slow_pc_count + 1u);
  u32 slot = slow_pc_empty_slot(jit->slow_table, jit->slow_table_capacity, pc);
  jit->slow_table[slot] = slow_pc_entry(pc);
  jit->slow_pc_count++;
}

bool can_inline(CachedOp const* op) {
  BlockOp const id = (BlockOp)op->id;
  if (id == BlockOp::Cop0) {
    // Inline the data moves and RFE. Rare BC0/unknown encodings keep the
    // checked helper path so exception and branch semantics stay exact.
    return op->rs == COP0_RS_MFC0 || op->rs == COP0_RS_MTC0 ||
           (op->rs == COP0_RS_CO && op->funct == COP0_FUNCT_RFE);
  }
  switch (id) {
  case BlockOp::Nop:
  case BlockOp::Sll:
  case BlockOp::Srl:
  case BlockOp::Sra:
  case BlockOp::Sllv:
  case BlockOp::Srlv:
  case BlockOp::Srav:
  case BlockOp::Addu:
  case BlockOp::Subu:
  case BlockOp::Addiu:
  case BlockOp::Add:
  case BlockOp::Sub:
  case BlockOp::Addi:
  case BlockOp::And:
  case BlockOp::Or:
  case BlockOp::Xor:
  case BlockOp::Nor:
  case BlockOp::Slt:
  case BlockOp::Sltu:
  case BlockOp::Slti:
  case BlockOp::Sltiu:
  case BlockOp::Andi:
  case BlockOp::Ori:
  case BlockOp::Xori:
  case BlockOp::Lui:
  case BlockOp::J:
  case BlockOp::Jal:
  case BlockOp::Beq:
  case BlockOp::Bne:
  case BlockOp::Blez:
  case BlockOp::Bgtz:
  case BlockOp::Regimm:
  case BlockOp::Jr:
  case BlockOp::Jalr:
  case BlockOp::Bc2:
  case BlockOp::Cop2:
  case BlockOp::Mult:
  case BlockOp::Multu:
  case BlockOp::Div:
  case BlockOp::Divu:
  case BlockOp::Mfhi:
  case BlockOp::Mthi:
  case BlockOp::Mflo:
  case BlockOp::Mtlo:
  case BlockOp::Lb:
  case BlockOp::Lh:
  case BlockOp::Lwl:
  case BlockOp::Lw:
  case BlockOp::Lbu:
  case BlockOp::Lhu:
  case BlockOp::Lwr:
  case BlockOp::Sb:
  case BlockOp::Sh:
  case BlockOp::Swl:
  case BlockOp::Sw:
  case BlockOp::Swr:
  case BlockOp::Lwc2:
  case BlockOp::Swc2:
    return true;
  default:
    return false;
  }
}

// The interpreter's per-op bookkeeping, reduced to the fetch cost. Branch ops
// write `next_pc`; the rest of the pc/exception state is restored once at the
// block boundary. Keeping six bookkeeping stores out of every op is what makes
// the generated code competitive. `openspec/changes/fast-core/design.md`.
static void emit_add_cycles(JitEncoder& a, u32 cycles) {
  if (cycles != 0) {
    a.add(JIT_CYCLES_REG, asmjit::imm((u64)cycles));
  }
}

static void emit_sub_cycles(JitEncoder& a, u32 cycles) {
  if (cycles != 0) {
    a.sub(JIT_CYCLES_REG, asmjit::imm((u64)cycles));
  }
}

void emit_common(JitEncoder& a, CachedOp const* op) {
  emit_add_cycles(a, op->fetch_cycles);
}

// Integer loads and stores. With a guest window, RAM and BIOS accesses go
// straight to `[r12 + rax]`; without one, the phase-3 software RAM path stays.
// Everything else, including a misaligned access and a BIOS store, goes to the
// C handler so faults and device side effects keep the interpreter's order.
// ps1_docs/system/memorymap.md
static void emit_load_mem(JitEncoder& a, x86::Mem mem, u32 width, bool sign) {
  mem.set_size(width);
  if (width <= 2) {
    if (sign) {
      a.movsx(x86::eax, mem);
    } else {
      a.movzx(x86::eax, mem);
    }
  } else {
    a.mov(x86::eax, mem);
  }
}

static void emit_direct_load(JitEncoder& a, u32 width, bool sign,
                             x86::Gp index) {
  emit_load_mem(a, x86::ptr(x86::r12, index), width, sign);
}

static void emit_store_width_mem(JitEncoder& a, u32 width, x86::Mem mem) {
  mem.set_size(width);
  if (width == 1) {
    a.mov(mem, x86::cl);
  } else if (width == 2) {
    a.mov(mem, x86::cx);
  } else {
    a.mov(mem, x86::ecx);
  }
}

struct JitRegCache;
static void cache_read(JitEncoder& a, JitRegCache* cache, u32 guest,
                       x86::Gp scratch);
static void cache_write(JitEncoder& a, JitRegCache* cache, u32 guest,
                        x86::Gp value, bool keep);

static void emit_gte_read_data(JitEncoder& a, u32 reg);
static void emit_gte_write_data(JitEncoder& a, u32 reg);
static void emit_gte_read_control(JitEncoder& a, u32 reg);
static void emit_gte_write_control(JitEncoder& a, u32 reg);

static void emit_store_value(JitEncoder& a, JitRegCache* cache,
                             CachedOp const* op) {
  if ((BlockOp)op->id == BlockOp::Swc2) {
    emit_gte_read_data(a, op->rt);
    a.mov(x86::ecx, x86::eax);
  } else {
    cache_read(a, cache, op->rt, x86::ecx);
  }
}

static u32 emit_store_to_mem(JitEncoder& a, JitRegCache* cache,
                             CachedOp const* op, u32 width, x86::Mem mem) {
  emit_store_value(a, cache, op);
  u32 offset = (u32)a.offset();
  emit_store_width_mem(a, width, mem);
  return offset;
}

// The checked BIOS data cost changes with COM_DELAY, so read it at run time.
static void emit_bios_data_cost(JitEncoder& a) {
  a.movzx(x86::ecx, x86::byte_ptr(x86::rbp, offsetof(Bus, bios_cycles)));
  a.dec(x86::ecx);
  a.add(JIT_CYCLES_REG, x86::rcx);
}

static void emit_load_commit(JitEncoder& a, CachedOp const* op,
                             JitRegCache* cache, u32 future_reads) {
  if (op->load_mode == BLOCK_LOAD_IMMEDIATE) {
    bool keep = (future_reads & (1u << op->rt)) != 0;
    cache_write(a, cache, op->rt, x86::eax, keep);
  } else if (op->load_mode == BLOCK_LOAD_DELAYED) {
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pending_load) +
                                       offsetof(PendingLoad, reg)),
          asmjit::imm((u32)op->rt));
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pending_load) +
                                       offsetof(PendingLoad, value)),
          x86::eax);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, pending_load) +
                                      offsetof(PendingLoad, valid)),
          asmjit::imm(1));
  }
}

static void emit_memory_load_commit(JitEncoder& a, CachedOp const* op,
                                    JitRegCache* cache, u32 future_reads) {
  if ((BlockOp)op->id == BlockOp::Lwc2) {
    emit_gte_write_data(a, op->rt);
  } else {
    emit_load_commit(a, op, cache, future_reads);
  }
}

inline constexpr u32 JIT_GPR_CACHE_SLOTS = 4;
inline constexpr u8 JIT_INVALID_GUEST = 0xFF;
inline constexpr u32 JIT_NO_CACHE_SLOT = JIT_GPR_CACHE_SLOTS;

struct JitRegCache {
  u8 guest[JIT_GPR_CACHE_SLOTS];
  bool dirty[JIT_GPR_CACHE_SLOTS];
  u8 last_use[JIT_GPR_CACHE_SLOTS];
  u8 tick;
};

struct JitStub {
  asmjit::Label label;
  asmjit::Label scratch_label;
  asmjit::Label resume_label;
  asmjit::Label commit_label;
  CachedOp const* op;
  u32 guest_pc;
  u32 index;
  u32 slot_offset;
  u32 access_offset;
  u32 slot_offset2;
  u32 access_offset2;
  u32 stub_offset;
  u32 scratch_stub_offset;
  u32 size_sign;
  JitRegCache resume_cache;
  u8 cache_guest[JIT_GPR_CACHE_SLOTS];
  u8 cache_dirty[JIT_GPR_CACHE_SLOTS];
  bool is_store;
  bool has_second_site;
  bool has_scratch_stub;
};

static x86::Mem guest_gpr_mem(u32 guest) {
  return x86::dword_ptr(x86::rbx,
                        (int32_t)(offsetof(Cpu, gpr) + guest * sizeof(u32)));
}

// Block-local guest register cache. Four volatile registers hold the values
// that are read again before the next memory access, branch, helper, or block
// boundary. Values that cross one of those boundaries stay in Cpu::gpr[].
inline x86::Gp const JIT_GPR_CACHE_HOSTS[JIT_GPR_CACHE_SLOTS] = {
    x86::r8d, x86::r9d, x86::r10d, x86::r11d};

static void cache_clear(JitRegCache* cache) {
  for (u32 i = 0; i < JIT_GPR_CACHE_SLOTS; i++) {
    cache->guest[i] = JIT_INVALID_GUEST;
    cache->dirty[i] = false;
    cache->last_use[i] = 0;
  }
  cache->tick = 0;
}

static u32 cache_find(JitRegCache const* cache, u32 guest) {
  for (u32 i = 0; i < JIT_GPR_CACHE_SLOTS; i++) {
    if (cache->guest[i] == guest) {
      return i;
    }
  }
  return JIT_NO_CACHE_SLOT;
}

static void cache_spill_slot(JitEncoder& a, JitRegCache* cache, u32 slot) {
  u32 const guest = cache->guest[slot];
  if (guest != JIT_INVALID_GUEST && cache->dirty[slot]) {
    a.mov(guest_gpr_mem(guest), JIT_GPR_CACHE_HOSTS[slot]);
    cache->dirty[slot] = false;
  }
}

static void cache_spill_dirty(JitEncoder& a, JitRegCache* cache) {
  for (u32 i = 0; i < JIT_GPR_CACHE_SLOTS; i++) {
    cache_spill_slot(a, cache, i);
  }
}

static void cache_flush(JitEncoder& a, JitRegCache* cache) {
  cache_spill_dirty(a, cache);
  cache_clear(cache);
}

static u32 cache_alloc(JitEncoder& a, JitRegCache* cache) {
  for (u32 i = 0; i < JIT_GPR_CACHE_SLOTS; i++) {
    if (cache->guest[i] == JIT_INVALID_GUEST) {
      return i;
    }
  }
  u32 victim = 0;
  for (u32 i = 1; i < JIT_GPR_CACHE_SLOTS; i++) {
    if (cache->last_use[i] < cache->last_use[victim]) {
      victim = i;
    }
  }
  cache_spill_slot(a, cache, victim);
  cache->guest[victim] = JIT_INVALID_GUEST;
  return victim;
}

// Reads a guest register into an explicit scratch register. A cached value is
// copied so an in-place ALU result cannot corrupt another live register.
static void cache_read(JitEncoder& a, JitRegCache* cache, u32 guest,
                       x86::Gp scratch) {
  if (guest == 0) {
    a.xor_(scratch, scratch);
    return;
  }
  u32 slot = cache_find(cache, guest);
  if (slot < JIT_GPR_CACHE_SLOTS) {
    a.mov(scratch, JIT_GPR_CACHE_HOSTS[slot]);
    cache->last_use[slot] = ++cache->tick;
    return;
  }
  a.mov(scratch, guest_gpr_mem(guest));
}

static void cache_write(JitEncoder& a, JitRegCache* cache, u32 guest,
                        x86::Gp value, bool keep) {
  if (guest == 0) {
    return;
  }
  u32 slot = cache_find(cache, guest);
  if (!keep) {
    if (slot < JIT_GPR_CACHE_SLOTS) {
      cache->guest[slot] = JIT_INVALID_GUEST;
      cache->dirty[slot] = false;
    }
    a.mov(guest_gpr_mem(guest), value);
    return;
  }
  if (slot == JIT_NO_CACHE_SLOT) {
    slot = cache_alloc(a, cache);
  }
  a.mov(JIT_GPR_CACHE_HOSTS[slot], value);
  cache->guest[slot] = (u8)guest;
  cache->dirty[slot] = true;
  cache->last_use[slot] = ++cache->tick;
}

static void cache_snapshot_mapping(JitRegCache const* cache, u8* guest,
                                   u8* dirty) {
  for (u32 slot = 0; slot < JIT_GPR_CACHE_SLOTS; slot++) {
    guest[slot] = cache->guest[slot];
    dirty[slot] = cache->dirty[slot] ? 1 : 0;
  }
}

static void cache_restore_mapping(JitRegCache* cache, u8 const* guest,
                                  u8 const* dirty) {
  cache_clear(cache);
  for (u32 slot = 0; slot < JIT_GPR_CACHE_SLOTS; slot++) {
    cache->guest[slot] = guest[slot];
    cache->dirty[slot] = dirty[slot] != 0;
  }
}

struct JitSideExit {
  asmjit::Label label;
  u32 target;
  u32 current_pc;
  JitRegCache cache;
};

struct JitColdExit {
  asmjit::Label label;
  CachedOp const* op;
  u32 pc;
  u32 index;
  JitRegCache cache;
};

struct JitEmitState {
  JitStub stubs[BLOCK_MAX_OPS];
  JitColdExit cold_exits[BLOCK_MAX_OPS];
  JitSideExit side_exits[4];
  bool inlined[BLOCK_MAX_OPS];
  u32 future_reads[BLOCK_MAX_OPS];
  JitRegCache cache;
  asmjit::Label block_tail;
  u32 total_ops;
  u32 count;
  u32 site_count;
  u32 cold_count;
  u32 side_exit_count;
  u32 chain_offset;
  u32 return_offset;
};

static bool op_is_control(BlockOp id) {
  switch (id) {
  case BlockOp::Jr:
  case BlockOp::Jalr:
  case BlockOp::Regimm:
  case BlockOp::J:
  case BlockOp::Jal:
  case BlockOp::Beq:
  case BlockOp::Bne:
  case BlockOp::Blez:
  case BlockOp::Bgtz:
  case BlockOp::Bc2:
    return true;
  default:
    return false;
  }
}

void emit_helper_call(JitEncoder& a, u32 index, JitRegCache* cache);
static void emit_cop2_cold_check(JitEncoder& a, CachedOp const* op, u32 pc,
                                 u32 index, JitEmitState* emit);

static void emit_reload_cache(JitEncoder& a, JitRegCache const* cache) {
  for (u32 slot = 0; slot < JIT_GPR_CACHE_SLOTS; slot++) {
    u32 guest = cache->guest[slot];
    if (guest == JIT_INVALID_GUEST) {
      continue;
    }
    a.mov(JIT_GPR_CACHE_HOSTS[slot], guest_gpr_mem(guest));
  }
}

// Valid scratchpad data bytes are the first 1 KiB of KUSEG 1F800000h and its
// KSEG0 mirror 9F800000h. Bit 31 distinguishes the two aliases and bits 10-30
// must be zero in the relative offset; the KSEG1 alias and the shared-page tail
// remain invalid and route through the checked bus path.
// ps1_docs/system/memorymap.md
static bool is_scratchpad_guest_va(u32 guest_va) {
  return (guest_va & JIT_SCRATCHPAD_RANGE_MASK) == JIT_SCRATCHPAD_BASE;
}

static bool scratchpad_offset(u32 addr, u32* out_offset) {
  if (!is_scratchpad_guest_va(addr)) {
    return false;
  }
  *out_offset = addr & JIT_SCRATCHPAD_OFFSET_MASK;
  return true;
}

// A checked memory access that cannot use the direct fastmem path. The helper
// already charges the fetch+data cycles, so take back the fetch cycles that
// emit_common already added before calling it. Returns after emitting the
// helper call; callers branch away on a nonzero status.
static void emit_slow_memory_call(JitEncoder& a, CachedOp const* op, u32 pc,
                                  u32 index, JitEmitState* emit) {
  emit_sub_cycles(a, op->fetch_cycles);
  cache_flush(a, &emit->cache);
  a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)), asmjit::imm(pc));
  if ((op->flags & BLOCK_OP_DELAY_SLOT) == 0) {
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(pc + 4));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(0));
  }
  emit_helper_call(a, index, &emit->cache);
  a.test(x86::al, x86::al);
}

// Leaves a block whose final op already ran through a helper and advanced the
// architectural pc state.
static void emit_helper_block_tail(JitEncoder& a, JitEmitState* emit) {
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, in_delay_slot)), asmjit::imm(0));
  a.jmp(emit->block_tail);
}

// Inline checked-memory path used when no fault-patch slot is available.
// A completed access falls through (the compile-time cache is empty after the
// helper call) or jumps to the block tail when this was the final op; only an
// exception or an immediate device boundary returns to the scheduler.
static void emit_slow_memory_inline(JitEncoder& a, CachedOp const* op, u32 pc,
                                    u32 index, asmjit::Label return_block,
                                    JitEmitState* emit) {
  emit_slow_memory_call(a, op, pc, index, emit);
  a.jnz(return_block);
  if (index + 1u == emit->total_ops) {
    emit_helper_block_tail(a, emit);
  }
}

// Out-of-line fault-handler stub for one dynamic access. A completed access
// reloads the post-op register cache and resumes the block; an exception or
// immediate boundary still returns to the scheduler.
static void emit_slow_memory_stub(JitEncoder& a, JitStub const& stub,
                                  asmjit::Label return_block,
                                  JitEmitState* emit) {
  emit_slow_memory_call(a, stub.op, stub.guest_pc, stub.index, emit);
  a.jnz(return_block);
  if (stub.index + 1u == emit->total_ops) {
    emit_helper_block_tail(a, emit);
    return;
  }
  emit_reload_cache(a, &stub.resume_cache);
  a.jmp(stub.resume_label);
}

static u32 emit_patch_slot(JitEncoder& a) {
  u32 offset = (u32)a.offset();
  for (u32 i = 0; i < JIT_PATCH_SLOT_SIZE; i++) {
    a.nop();
  }
  return offset;
}

static void emit_data_cost_branch(JitEncoder& a, x86::Gp addr_reg,
                                  asmjit::Label done) {
  asmjit::Label ram_cost = a.new_label();
  a.test(addr_reg, asmjit::imm(JIT_BIOS_REGION_MASK));
  a.jz(ram_cost);
  emit_bios_data_cost(a);
  a.jmp(done);
  a.bind(ram_cost);
  emit_add_cycles(a, JIT_RAM_DATA_CYCLE_ADJUST);
  a.bind(done);
}

static void emit_scratch_load(JitEncoder& a, x86::Mem mem, u32 width,
                              bool sign) {
  a.mov(x86::rcx, x86::qword_ptr(x86::rbp, (u32)offsetof(Bus, scratch)));
  emit_load_mem(a, mem, width, sign);
}

static void emit_scratch_store(JitEncoder& a, JitRegCache* cache,
                               CachedOp const* op, u32 width, x86::Mem mem) {
  emit_store_value(a, cache, op);
  a.mov(x86::rax, x86::qword_ptr(x86::rbp, (u32)offsetof(Bus, scratch)));
  emit_store_width_mem(a, width, mem);
}

static void emit_scratch_stub(JitEncoder& a, JitStub const& stub,
                              asmjit::Label commit_label, u32 width,
                              bool sign) {
  a.bind(stub.scratch_label);
  // Re-check the range because the same instruction can later run with a
  // different base value; invalid addresses fall back to the checked slow
  // stub, which raises the documented bus fault.
  a.mov(x86::ecx, x86::edx);
  a.sub(x86::ecx, asmjit::imm(JIT_SCRATCHPAD_BASE));
  a.test(x86::ecx, asmjit::imm(JIT_SCRATCHPAD_RANGE_MASK));
  a.jnz(stub.label);
  a.and_(x86::edx, asmjit::imm(JIT_SCRATCHPAD_OFFSET_MASK));
  if (stub.is_store) {
    JitRegCache cache{};
    cache_restore_mapping(&cache, stub.cache_guest, stub.cache_dirty);
    emit_scratch_store(a, &cache, stub.op, width, x86::ptr(x86::rax, x86::rdx));
    a.jmp(stub.resume_label);
    return;
  }
  emit_scratch_load(a, x86::ptr(x86::rcx, x86::rdx), width, sign);
  a.jmp(commit_label);
}

static bool block_op_is_store(BlockOp id) {
  return id == BlockOp::Sb || id == BlockOp::Sh || id == BlockOp::Sw ||
         id == BlockOp::Swl || id == BlockOp::Swr || id == BlockOp::Swc2;
}

void emit_memory(JitEncoder& a, Bus const* bus, CachedOp const* op, u32 pc,
                 asmjit::Label epilogue, JitEmitState* emit, bool patch,
                 bool slow_pc, u32 index) {
  BlockOp const id = (BlockOp)op->id;
  bool const is_store = block_op_is_store(id);
  u32 width = 4;
  bool sign = false;
  if (id == BlockOp::Lwc2 || id == BlockOp::Swc2) {
    // COP2 transfers require SR.CU2; disabled accesses must raise the
    // coprocessor-unusable exception instead of touching memory or GTE.
    emit_cop2_cold_check(a, op, pc, index, emit);
  }
  switch (id) {
  case BlockOp::Lb:
    width = 1;
    sign = true;
    break;
  case BlockOp::Lbu:
    width = 1;
    break;
  case BlockOp::Lh:
    width = 2;
    sign = true;
    break;
  case BlockOp::Lhu:
    width = 2;
    break;
  case BlockOp::Lw:
  case BlockOp::Lwc2:
  case BlockOp::Lwl:
  case BlockOp::Lwr:
  case BlockOp::Swl:
  case BlockOp::Swr:
  case BlockOp::Swc2:
    width = 4;
    break;
  case BlockOp::Sb:
    width = 1;
    break;
  case BlockOp::Sh:
    width = 2;
    break;
  case BlockOp::Sw:
    width = 4;
    break;
  default:
    NOTREACHED();
    break;
  }
  u32 const size_sign = width | (sign ? 8u : 0u);
  DCHECK(emit->count < (u32)countof(emit->stubs));
  bool const fastmem = bus->fastmem_base != nullptr;
  bool const is_unaligned = id == BlockOp::Lwl || id == BlockOp::Lwr ||
                            id == BlockOp::Swl || id == BlockOp::Swr;

  if (is_unaligned) {
    if (!fastmem || !patch || slow_pc) {
      emit_slow_memory_inline(a, op, pc, index, epilogue, emit);
      return;
    }
    asmjit::Label slow = a.new_label();
    asmjit::Label resume = a.new_label();
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.add(x86::eax, asmjit::imm(op->aux));
    a.mov(x86::edx, x86::eax);
    a.and_(x86::edx, asmjit::imm(~3u));
    a.mov(x86::esi, x86::eax);
    a.and_(x86::esi, asmjit::imm(3u));
    a.shl(x86::esi, asmjit::imm(3));

    DCHECK(emit->count < (u32)countof(emit->stubs));
    JitStub& stub = emit->stubs[emit->count++];
    stub = {};
    stub.label = slow;
    stub.resume_label = resume;
    stub.op = op;
    stub.guest_pc = pc;
    stub.index = index;
    stub.size_sign = size_sign;
    stub.is_store = is_store;
    stub.has_scratch_stub = false;
    cache_snapshot_mapping(&emit->cache, stub.cache_guest, stub.cache_dirty);

    if (!is_store) {
      stub.has_second_site = false;
      emit->site_count++;
      u32 const slot_offset = emit_patch_slot(a);
      u32 const access_offset = (u32)a.offset();
      emit_direct_load(a, 4, false, x86::rdx);
      stub.slot_offset = slot_offset;
      stub.access_offset = access_offset;

      asmjit::Label cost_done = a.new_label();
      emit_data_cost_branch(a, x86::edx, cost_done);

      // Merge the aligned word with the destination register's old value.
      cache_read(a, &emit->cache, op->rt, x86::edx);
      if (id == BlockOp::Lwl) {
        a.mov(x86::ecx, asmjit::imm(JIT_WORD_MERGE_SHIFT));
        a.sub(x86::ecx, x86::esi);
        a.shl(x86::eax, x86::cl);
        a.mov(x86::ecx, x86::esi);
        a.mov(x86::esi, asmjit::imm(JIT_LOW24_MASK));
        a.shr(x86::esi, x86::cl);
        a.and_(x86::edx, x86::esi);
      } else {
        a.mov(x86::ecx, x86::esi);
        a.shr(x86::eax, x86::cl);
        a.mov(x86::ecx, asmjit::imm(JIT_WORD_MERGE_SHIFT));
        a.sub(x86::ecx, x86::esi);
        a.mov(x86::esi, asmjit::imm(JIT_HIGH24_MASK));
        a.shl(x86::esi, x86::cl);
        a.and_(x86::edx, x86::esi);
      }
      a.or_(x86::eax, x86::edx);
      emit_load_commit(a, op, &emit->cache, emit->future_reads[index]);
    } else {
      stub.has_second_site = true;
      emit->site_count += 2;
      u32 const slot_offset = emit_patch_slot(a);
      u32 const access_offset = (u32)a.offset();
      emit_direct_load(a, 4, false, x86::rdx);
      stub.slot_offset = slot_offset;
      stub.access_offset = access_offset;

      cache_read(a, &emit->cache, op->rt, x86::ecx);
      a.push(x86::rdx);
      a.mov(x86::edx, x86::ecx);
      if (id == BlockOp::Swl) {
        a.mov(x86::ecx, asmjit::imm(JIT_WORD_MERGE_SHIFT));
        a.sub(x86::ecx, x86::esi);
        a.shr(x86::edx, x86::cl);
        a.mov(x86::ecx, x86::esi);
        a.mov(x86::esi, asmjit::imm(JIT_HIGH24_MASK));
        a.shl(x86::esi, x86::cl);
        a.and_(x86::eax, x86::esi);
      } else {
        a.mov(x86::ecx, x86::esi);
        a.shl(x86::edx, x86::cl);
        a.mov(x86::ecx, asmjit::imm(JIT_WORD_MERGE_SHIFT));
        a.sub(x86::ecx, x86::esi);
        a.mov(x86::esi, asmjit::imm(JIT_LOW24_MASK));
        a.shr(x86::esi, x86::cl);
        a.and_(x86::eax, x86::esi);
      }
      a.or_(x86::eax, x86::edx);
      a.pop(x86::rdx);

      u32 const slot_offset2 = emit_patch_slot(a);
      u32 const access_offset2 = (u32)a.offset();
      a.mov(x86::dword_ptr(x86::r12, x86::rdx), x86::eax);
      stub.slot_offset2 = slot_offset2;
      stub.access_offset2 = access_offset2;

      asmjit::Label cost_done = a.new_label();
      emit_data_cost_branch(a, x86::edx, cost_done);
    }
    stub.resume_cache = emit->cache;
    a.bind(resume);
    return;
  }

  // A zero base register makes the guest address a compile-time constant.
  // Ask the bus once; a mapped address skips the patch slot and alignment
  // test, and anything else takes the checked path directly.
  if (fastmem && op->rs == 0) {
    u32 addr = (u32)op->aux;
    u32 scratch_offset = 0;
    // The scratchpad is served from the arena-backed Bus::scratch pointer:
    // its 1 KiB range shares a 4 KiB host page with the I/O block and the
    // invalid tail, so only the valid offset window is ever direct.
    if (!slow_pc && (addr & (width - 1u)) == 0 &&
        scratchpad_offset(addr, &scratch_offset)) {
      if (is_store) {
        emit_scratch_store(a, &emit->cache, op, width,
                           x86::ptr(x86::rax, (s64)scratch_offset));
      } else {
        emit_scratch_load(a, x86::ptr(x86::rcx, (s64)scratch_offset), width,
                          sign);
        // Scratchpad data costs one cycle, already covered by the fetch
        // cost emitted for this op.
        emit_memory_load_commit(a, op, &emit->cache, emit->future_reads[index]);
      }
      return;
    }
    if (!slow_pc && bus_can_fastmem(bus, addr, width, is_store)) {
      a.mov(x86::edx, asmjit::imm(addr));
      if (is_store) {
        (void)emit_store_to_mem(a, &emit->cache, op, width,
                                x86::ptr(x86::r12, x86::rdx));
      } else {
        emit_direct_load(a, width, sign, x86::rdx);
        if ((addr & JIT_BIOS_REGION_MASK) != 0) {
          emit_bios_data_cost(a);
        } else {
          emit_add_cycles(a, JIT_RAM_DATA_CYCLE_ADJUST);
        }
        emit_memory_load_commit(a, op, &emit->cache, emit->future_reads[index]);
      }
      return;
    }
    emit_slow_memory_inline(a, op, pc, index, epilogue, emit);
    return;
  }

  if (fastmem) {
    if (!patch || slow_pc) {
      emit_slow_memory_inline(a, op, pc, index, epilogue, emit);
      return;
    }

    // One out-of-line slow path serves both the alignment/misalignment branch
    // and the fault handler's patched jump slot. Valid scratchpad addresses
    // fault once and are patched to the direct host-pointer stub, preserving
    // the 1 KiB range and the tail bus error without a per-access check on
    // ordinary RAM/BIOS accesses.
    asmjit::Label slow = a.new_label();
    asmjit::Label commit;
    if (!is_store) {
      commit = a.new_label();
    }
    asmjit::Label scratch = a.new_label();
    asmjit::Label resume = a.new_label();

    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.add(x86::eax, asmjit::imm(op->aux));
    // Zero-extend the 32-bit guest VA for the 64-bit window index.
    a.mov(x86::edx, x86::eax);
    if (width != 1) {
      a.test(x86::edx, asmjit::imm(width - 1));
      a.jnz(slow);
    }

    // The fault handler patches this slot to a jump to the stub. The slot is
    // an inert nop run on the common path; five bytes hold the patched jump.
    u32 slot_offset = emit_patch_slot(a);
    u32 access_offset;
    if (is_store) {
      access_offset = emit_store_to_mem(a, &emit->cache, op, width,
                                        x86::ptr(x86::r12, x86::rdx));
    } else {
      access_offset = (u32)a.offset();
      emit_direct_load(a, width, sign, x86::rdx);
    }

    // Snapshot the register cache at the access point before any post-load
    // commit changes the live guest mapping.
    DCHECK(emit->count < (u32)countof(emit->stubs));
    JitStub& stub = emit->stubs[emit->count++];
    stub = {};
    stub.label = slow;
    stub.scratch_label = scratch;
    stub.resume_label = resume;
    if (!is_store) {
      stub.commit_label = commit;
    }
    stub.op = op;
    stub.guest_pc = pc;
    stub.index = index;
    stub.slot_offset = slot_offset;
    stub.access_offset = access_offset;
    stub.size_sign = size_sign;
    stub.is_store = is_store;
    stub.has_second_site = false;
    stub.has_scratch_stub = true;
    emit->site_count++;
    cache_snapshot_mapping(&emit->cache, stub.cache_guest, stub.cache_dirty);

    if (!is_store) {
      emit_data_cost_branch(a, x86::edx, commit);
      emit_memory_load_commit(a, op, &emit->cache, emit->future_reads[index]);
    }
    stub.resume_cache = emit->cache;
    a.bind(resume);
    return;
  }

  // No-window fallback: keep the software RAM fast path.
  asmjit::Label slow = a.new_label();
  asmjit::Label resume = a.new_label();
  asmjit::Label after_slow = a.new_label();
  asmjit::Label commit;
  if (!is_store) {
    commit = a.new_label();
  }

  cache_read(a, &emit->cache, op->rs, x86::eax);
  a.add(x86::eax, asmjit::imm(op->aux));

  asmjit::Label segment_ok = a.new_label();

  // Valid segments are KUSEG below 512 MiB (top bits 0), KSEG0 (4), and
  // KSEG1 (5). The KUSEG hole and KSEG2 take the checked path, where they
  // fault instead of aliasing address zero.
  a.mov(x86::edx, x86::eax);
  a.shr(x86::edx, 29);
  a.cmp(x86::edx, asmjit::imm(4));
  a.je(segment_ok);
  a.cmp(x86::edx, asmjit::imm(5));
  a.je(segment_ok);
  a.test(x86::edx, x86::edx);
  a.jne(slow);

  a.bind(segment_ok);
  a.mov(x86::edx, x86::eax);
  a.and_(x86::edx, asmjit::imm(0x1FFFFFFFu));
  a.cmp(x86::edx, asmjit::imm(bus->ram_mirror_size));
  a.jae(slow);

  if (width != 1) {
    a.test(x86::eax, asmjit::imm(width - 1));
    a.jnz(slow);
  }

  a.and_(x86::edx, asmjit::imm(BUS_RAM_SIZE - 1));
  if (is_store) {
    emit_store_value(a, &emit->cache, op);
    emit_store_width_mem(a, width, x86::ptr(x86::r12, x86::rdx));
    // Fall through to the resume point.
  } else {
    emit_load_mem(a, x86::ptr(x86::r12, x86::rdx), width, sign);
    emit_add_cycles(a, JIT_RAM_DATA_CYCLE_ADJUST);
    a.jmp(commit);
  }

  JitRegCache pre_cache = emit->cache;
  if (!is_store) {
    a.bind(commit);
    emit_memory_load_commit(a, op, &emit->cache, emit->future_reads[index]);
  }
  a.bind(resume);
  JitRegCache post_cache = emit->cache;
  a.jmp(after_slow);

  emit->cache = pre_cache;
  a.bind(slow);
  emit_slow_memory_call(a, op, pc, index, emit);
  a.jnz(epilogue);
  if (index + 1u == emit->total_ops) {
    emit_helper_block_tail(a, emit);
  } else {
    emit_reload_cache(a, &post_cache);
    a.jmp(resume);
  }
  a.bind(after_slow);
  emit->cache = post_cache;
}

enum class CachedAlu : u8 {
  Add,
  Sub,
  And,
  Or,
  Xor,
  Nor,
  Slt,
  Sltu,
};

static void emit_cached_binary(JitEncoder& a, JitRegCache* cache,
                               CachedOp const* op, u32 future, CachedAlu kind) {
  cache_read(a, cache, op->rs, x86::eax);
  cache_read(a, cache, op->rt, x86::ecx);
  switch (kind) {
  case CachedAlu::Add:
    a.add(x86::eax, x86::ecx);
    break;
  case CachedAlu::Sub:
    a.sub(x86::eax, x86::ecx);
    break;
  case CachedAlu::And:
    a.and_(x86::eax, x86::ecx);
    break;
  case CachedAlu::Or:
    a.or_(x86::eax, x86::ecx);
    break;
  case CachedAlu::Xor:
    a.xor_(x86::eax, x86::ecx);
    break;
  case CachedAlu::Nor:
    a.or_(x86::eax, x86::ecx);
    a.not_(x86::eax);
    break;
  case CachedAlu::Slt:
    a.cmp(x86::eax, x86::ecx);
    a.setl(x86::al);
    a.movzx(x86::eax, x86::al);
    break;
  case CachedAlu::Sltu:
    a.cmp(x86::eax, x86::ecx);
    a.setb(x86::al);
    a.movzx(x86::eax, x86::al);
    break;
  }
  bool keep = (future & (1u << op->rd)) != 0;
  cache_write(a, cache, op->rd, x86::eax, keep);
}

static void emit_cached_immediate(JitEncoder& a, JitRegCache* cache,
                                  CachedOp const* op, u32 future,
                                  CachedAlu kind) {
  cache_read(a, cache, op->rs, x86::eax);
  switch (kind) {
  case CachedAlu::Add:
    a.add(x86::eax, asmjit::imm(op->aux));
    break;
  case CachedAlu::And:
    a.and_(x86::eax, asmjit::imm(op->aux));
    break;
  case CachedAlu::Or:
    a.or_(x86::eax, asmjit::imm(op->aux));
    break;
  case CachedAlu::Xor:
    a.xor_(x86::eax, asmjit::imm(op->aux));
    break;
  case CachedAlu::Slt:
    a.cmp(x86::eax, asmjit::imm(op->aux));
    a.setl(x86::al);
    a.movzx(x86::eax, x86::al);
    break;
  case CachedAlu::Sltu:
    a.cmp(x86::eax, asmjit::imm(op->aux));
    a.setb(x86::al);
    a.movzx(x86::eax, x86::al);
    break;
  default:
    NOTREACHED();
    break;
  }
  bool keep = (future & (1u << op->rt)) != 0;
  cache_write(a, cache, op->rt, x86::eax, keep);
}

static void emit_cached_shift(JitEncoder& a, JitRegCache* cache,
                              CachedOp const* op, u32 future, bool variable) {
  cache_read(a, cache, op->rt, x86::eax);
  if (variable) {
    cache_read(a, cache, op->rs, x86::ecx);
  }
  switch ((BlockOp)op->id) {
  case BlockOp::Sll:
  case BlockOp::Sllv:
    if (variable) {
      a.shl(x86::eax, x86::cl);
    } else {
      a.shl(x86::eax, asmjit::imm((u32)op->sa));
    }
    break;
  case BlockOp::Srl:
  case BlockOp::Srlv:
    if (variable) {
      a.shr(x86::eax, x86::cl);
    } else {
      a.shr(x86::eax, asmjit::imm((u32)op->sa));
    }
    break;
  case BlockOp::Sra:
  case BlockOp::Srav:
    if (variable) {
      a.sar(x86::eax, x86::cl);
    } else {
      a.sar(x86::eax, asmjit::imm((u32)op->sa));
    }
    break;
  default:
    NOTREACHED();
    break;
  }
  bool keep = (future & (1u << op->rd)) != 0;
  cache_write(a, cache, op->rd, x86::eax, keep);
}

static bool block_op_is_memory(BlockOp id) {
  switch (id) {
  case BlockOp::Lb:
  case BlockOp::Lh:
  case BlockOp::Lwl:
  case BlockOp::Lw:
  case BlockOp::Lbu:
  case BlockOp::Lhu:
  case BlockOp::Lwr:
  case BlockOp::Sb:
  case BlockOp::Sh:
  case BlockOp::Swl:
  case BlockOp::Sw:
  case BlockOp::Swr:
  case BlockOp::Lwc2:
  case BlockOp::Swc2:
    return true;
  default:
    return false;
  }
}

static void emit_gte_call(JitEncoder& a, u32 command, u32 pc) {
  a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)), JIT_CYCLES_REG);
#if defined(_WIN32)
  a.mov(x86::r8d, asmjit::imm(pc));
  a.mov(x86::edx, asmjit::imm(command));
  a.mov(x86::rcx, x86::rbx);
#else
  a.mov(x86::edx, asmjit::imm(pc));
  a.mov(x86::esi, asmjit::imm(command));
  a.mov(x86::rdi, x86::rbx);
#endif
  a.mov(x86::rax, asmjit::imm((uint64_t)(uintptr_t)&cpu_jit_gte));
  a.call(x86::rax);
  a.mov(JIT_CYCLES_REG, x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)));
}

static bool block_op_uses_gpr_cache(BlockOp id) {
  switch (id) {
  case BlockOp::Nop:
  case BlockOp::Sll:
  case BlockOp::Srl:
  case BlockOp::Sra:
  case BlockOp::Sllv:
  case BlockOp::Srlv:
  case BlockOp::Srav:
  case BlockOp::Addu:
  case BlockOp::Subu:
  case BlockOp::Add:
  case BlockOp::Sub:
  case BlockOp::Addi:
  case BlockOp::Addiu:
  case BlockOp::And:
  case BlockOp::Or:
  case BlockOp::Xor:
  case BlockOp::Nor:
  case BlockOp::Slt:
  case BlockOp::Sltu:
  case BlockOp::Mult:
  case BlockOp::Multu:
  case BlockOp::Div:
  case BlockOp::Divu:
  case BlockOp::Mfhi:
  case BlockOp::Mthi:
  case BlockOp::Mflo:
  case BlockOp::Mtlo:
  case BlockOp::Slti:
  case BlockOp::Sltiu:
  case BlockOp::Andi:
  case BlockOp::Ori:
  case BlockOp::Xori:
  case BlockOp::Lui:
  case BlockOp::Cop0:
  case BlockOp::Cop2:
    return true;
  default:
    return false;
  }
}

static asmjit::Label emit_cold_exit(JitEncoder& a, CachedOp const* op, u32 pc,
                                    u32 index, JitEmitState* emit) {
  DCHECK(emit->cold_count < (u32)countof(emit->cold_exits));
  JitColdExit& cold = emit->cold_exits[emit->cold_count++];
  cold.op = op;
  cold.pc = pc;
  cold.index = index;
  cold.cache = emit->cache;
  cold.label = a.new_label();
  return cold.label;
}

constexpr u32 JIT_GTE_OFFSET = (u32)offsetof(Cpu, gte);
constexpr u32 GTE_DATA_MAC0_REG = 24;
constexpr u32 GTE_DATA_MAC3_REG = 27;
constexpr u32 GTE_SXY_WORD_BYTES = 4;
constexpr u32 GTE_IRGB_REG_MASK = 0x7FFFu;
constexpr u32 GTE_IR_COMPONENT_MASK = 0x1Fu;
constexpr u32 GTE_IR_COMPONENT_MAX = 0x1Fu;
constexpr u32 GTE_IR_FRACTION_BITS = 7;
constexpr u32 GTE_IRGB_GREEN_SHIFT = 5;
constexpr u32 GTE_IRGB_BLUE_SHIFT = 10;
constexpr u32 GTE_FLAG_WRITABLE_MASK = 0x7FFFF000u;
constexpr u32 GTE_FLAG_STICKY_MASK = 0x7F87E000u;
constexpr u32 GTE_FLAG_ERROR_BIT = 0x80000000u;
constexpr u32 GTE_LZCR_BITS = 32;
constexpr u32 GTE_LZCR_BIT_INDEX = 31;

static x86::Mem cop0_dword(u32 reg) {
  return x86::dword_ptr(x86::rbx,
                        (int32_t)(offsetof(Cpu, cop0) + reg * sizeof(u32)));
}

static x86::Mem gte_dword(u32 offset) {
  return x86::dword_ptr(x86::rbx, (int32_t)(JIT_GTE_OFFSET + offset));
}

static x86::Mem gte_word(u32 offset) {
  return x86::word_ptr(x86::rbx, (int32_t)(JIT_GTE_OFFSET + offset));
}

static x86::Mem gte_qword(u32 offset) {
  return x86::qword_ptr(x86::rbx, (int32_t)(JIT_GTE_OFFSET + offset));
}

static void emit_cop2_cold_check(JitEncoder& a, CachedOp const* op, u32 pc,
                                 u32 index, JitEmitState* emit) {
  asmjit::Label cold_label = emit_cold_exit(a, op, pc, index, emit);
  a.mov(x86::edx, cop0_dword(COP0_SR));
  a.test(x86::edx, asmjit::imm(SR_CU2));
  a.jz(cold_label);
}

static void emit_gte_store_sized(JitEncoder& a, GteRegAccess const* access) {
  if (access->size == 4) {
    a.mov(gte_dword(access->offset), x86::eax);
  } else {
    a.mov(gte_word(access->offset), x86::ax);
  }
}

static void emit_gte_load_stored(JitEncoder& a, GteRegAccess const* access) {
  if (access->size == 4) {
    a.mov(x86::eax, gte_dword(access->offset));
  } else if (access->sign) {
    a.movsx(x86::eax, gte_word(access->offset));
  } else {
    a.movzx(x86::eax, gte_word(access->offset));
  }
}

// Maps one 5-bit IRGB field into an IR component with the GTE's 7-bit
// fractional shift.
static void emit_gte_write_irgb_component(JitEncoder& a, u32 ir_offset,
                                          u32 shift) {
  a.mov(x86::edx, x86::ecx);
  if (shift != 0) {
    a.shr(x86::edx, asmjit::imm(shift));
  }
  a.and_(x86::edx, asmjit::imm(GTE_IR_COMPONENT_MASK));
  a.shl(x86::edx, asmjit::imm(GTE_IR_FRACTION_BITS));
  a.mov(gte_word((u32)offsetof(Gte, ir) + ir_offset), x86::dx);
}

static void emit_gte_write_data(JitEncoder& a, u32 reg) {
  GteRegAccess const* access = gte_data_access(reg);
  if (access == nullptr) {
    return;
  }
  switch (access->write) {
  case GteRegWrite::None:
    break;
  case GteRegWrite::Stored:
    emit_gte_store_sized(a, access);
    // Keep the wider intermediates used by the next command in step with
    // what software wrote to MAC0/MAC3.
    if (reg == GTE_DATA_MAC0_REG || reg == GTE_DATA_MAC3_REG) {
      u32 const mac_offset = reg == GTE_DATA_MAC0_REG
                                 ? (u32)offsetof(Gte, s_mac0)
                                 : (u32)offsetof(Gte, s_mac3);
      a.movsxd(x86::rcx, x86::eax);
      a.mov(gte_qword(mac_offset), x86::rcx);
    }
    break;
  case GteRegWrite::SxyFifo: {
    // SXY FIFO shift: SXY0 <- SXY1, SXY1 <- SXY2, SXY2 <- written SXY3.
    constexpr u32 SXY = (u32)offsetof(Gte, sxy);
    a.mov(gte_dword(SXY + 3u * GTE_SXY_WORD_BYTES), x86::eax);
    a.mov(x86::ecx, gte_dword(SXY + 1u * GTE_SXY_WORD_BYTES));
    a.mov(x86::edx, gte_dword(SXY + 2u * GTE_SXY_WORD_BYTES));
    a.mov(gte_dword(SXY + 0u * GTE_SXY_WORD_BYTES), x86::ecx);
    a.mov(gte_dword(SXY + 1u * GTE_SXY_WORD_BYTES), x86::edx);
    a.mov(gte_dword(SXY + 2u * GTE_SXY_WORD_BYTES), x86::eax);
    break;
  }
  case GteRegWrite::Irgb: {
    a.mov(x86::ecx, x86::eax);
    a.and_(x86::ecx, asmjit::imm(GTE_IRGB_REG_MASK));
    a.mov(gte_word((u32)offsetof(Gte, irgb)), x86::cx);
    emit_gte_write_irgb_component(a, 2, 0);
    emit_gte_write_irgb_component(a, 4, GTE_IRGB_GREEN_SHIFT);
    emit_gte_write_irgb_component(a, 6, GTE_IRGB_BLUE_SHIFT);
    break;
  }
  case GteRegWrite::Lzcs: {
    // LZCR counts leading bits equal to the sign bit: XOR with the
    // sign-extended sign, then take 31 - highest set bit (32 for zero).
    a.mov(gte_dword((u32)offsetof(Gte, lzcs)), x86::eax);
    a.mov(x86::ecx, x86::eax);
    a.sar(x86::ecx, asmjit::imm(31));
    a.xor_(x86::ecx, x86::eax);
    a.mov(x86::edx, asmjit::imm(GTE_LZCR_BITS));
    asmjit::Label done = a.new_label();
    a.test(x86::ecx, x86::ecx);
    a.jz(done);
    a.bsr(x86::edx, x86::ecx);
    a.mov(x86::ecx, asmjit::imm(GTE_LZCR_BIT_INDEX));
    a.sub(x86::ecx, x86::edx);
    a.mov(x86::edx, x86::ecx);
    a.bind(done);
    a.mov(gte_dword((u32)offsetof(Gte, lzcr)), x86::edx);
    break;
  }
  case GteRegWrite::Flag:
    break;
  }
}

static void emit_gte_write_control(JitEncoder& a, u32 reg) {
  GteRegAccess const* access = gte_control_access(32u + reg);
  if (access == nullptr) {
    return;
  }
  if (access->write == GteRegWrite::Flag) {
    a.and_(x86::eax, asmjit::imm(GTE_FLAG_WRITABLE_MASK));
    a.mov(gte_dword(access->offset), x86::eax);
    return;
  }
  emit_gte_store_sized(a, access);
}

static void emit_gte_irgb_component(JitEncoder& a, u32 ir_offset) {
  a.movsx(x86::eax, gte_word((u32)offsetof(Gte, ir) + ir_offset));
  a.sar(x86::eax, asmjit::imm(GTE_IR_FRACTION_BITS));
  asmjit::Label non_negative = a.new_label();
  asmjit::Label done = a.new_label();
  a.cmp(x86::eax, asmjit::imm(0));
  a.jge(non_negative);
  a.xor_(x86::eax, x86::eax);
  a.jmp(done);
  a.bind(non_negative);
  a.cmp(x86::eax, asmjit::imm(GTE_IR_COMPONENT_MAX));
  a.jle(done);
  a.mov(x86::eax, asmjit::imm(GTE_IR_COMPONENT_MAX));
  a.bind(done);
}

static void emit_gte_read_data(JitEncoder& a, u32 reg) {
  GteRegAccess const* access = gte_data_access(reg);
  if (access == nullptr || access->read == GteRegRead::None) {
    a.xor_(x86::eax, x86::eax);
    return;
  }
  if (access->read == GteRegRead::Irgb) {
    emit_gte_irgb_component(a, 2);
    a.mov(x86::ecx, x86::eax);
    emit_gte_irgb_component(a, 4);
    a.shl(x86::eax, asmjit::imm(GTE_IRGB_GREEN_SHIFT));
    a.or_(x86::ecx, x86::eax);
    emit_gte_irgb_component(a, 6);
    a.shl(x86::eax, asmjit::imm(GTE_IRGB_BLUE_SHIFT));
    a.or_(x86::ecx, x86::eax);
    a.mov(gte_word((u32)offsetof(Gte, irgb)), x86::cx);
    a.movzx(x86::eax, x86::cx);
    return;
  }
  emit_gte_load_stored(a, access);
}

static void emit_gte_read_control(JitEncoder& a, u32 reg) {
  GteRegAccess const* access = gte_control_access(32u + reg);
  if (access == nullptr || access->read == GteRegRead::None) {
    a.xor_(x86::eax, x86::eax);
    return;
  }
  if (access->read == GteRegRead::Flag) {
    a.mov(x86::eax, gte_dword(access->offset));
    a.mov(x86::ecx, x86::eax);
    a.and_(x86::eax, asmjit::imm(GTE_FLAG_WRITABLE_MASK));
    a.and_(x86::ecx, asmjit::imm(GTE_FLAG_STICKY_MASK));
    asmjit::Label done = a.new_label();
    a.test(x86::ecx, x86::ecx);
    a.jz(done);
    a.or_(x86::eax, asmjit::imm(GTE_FLAG_ERROR_BIT));
    a.bind(done);
    return;
  }
  emit_gte_load_stored(a, access);
}

static void emit_cached_checked_binary(JitEncoder& a, CachedOp const* op,
                                       u32 pc, u32 index, JitEmitState* emit,
                                       CachedAlu kind) {
  asmjit::Label cold = emit_cold_exit(a, op, pc, index, emit);
  cache_read(a, &emit->cache, op->rs, x86::eax);
  cache_read(a, &emit->cache, op->rt, x86::ecx);
  switch (kind) {
  case CachedAlu::Add:
    a.add(x86::eax, x86::ecx);
    break;
  case CachedAlu::Sub:
    a.sub(x86::eax, x86::ecx);
    break;
  default:
    NOTREACHED();
    break;
  }
  a.jo(cold);
  bool keep = (emit->future_reads[index] & (1u << op->rd)) != 0;
  cache_write(a, &emit->cache, op->rd, x86::eax, keep);
}

static void emit_cached_checked_immediate(JitEncoder& a, CachedOp const* op,
                                          u32 pc, u32 index,
                                          JitEmitState* emit) {
  asmjit::Label cold = emit_cold_exit(a, op, pc, index, emit);
  cache_read(a, &emit->cache, op->rs, x86::eax);
  a.add(x86::eax, asmjit::imm(op->aux));
  a.jo(cold);
  bool keep = (emit->future_reads[index] & (1u << op->rt)) != 0;
  cache_write(a, &emit->cache, op->rt, x86::eax, keep);
}

static void emit_refresh_irq_pending(JitEncoder& a) {
  asmjit::Label done = a.new_label();
  a.mov(x86::eax, cop0_dword(COP0_SR));
  a.xor_(x86::edx, x86::edx);
  a.test(x86::eax, asmjit::imm(SR_IEC));
  a.jz(done);
  a.and_(x86::eax, asmjit::imm(CAUSE_IP0 | CAUSE_IP1 | CAUSE_IP2));
  a.mov(x86::edx, cop0_dword(COP0_CAUSE));
  a.and_(x86::edx, x86::eax);
  a.bind(done);
  a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, irq_pending)), x86::edx);
}

static void emit_branch_flags(JitEncoder& a, u8 taken) {
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)),
        asmjit::imm(taken));
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
}

static void emit_branch_result(JitEncoder& a, x86::Gp next_pc, x86::Gp taken) {
  a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), next_pc);
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), taken);
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
}

void emit_inline(JitEncoder& a, Bus const* bus, CachedOp const* op, u32 pc,
                 asmjit::Label epilogue, JitEmitState* emit, bool patch,
                 bool slow_pc, u32 index) {
  emit_common(a, op);
  BlockOp const id = (BlockOp)op->id;
  u32 const future = emit->future_reads[index];

  if (block_op_is_memory(id)) {
    emit_memory(a, bus, op, pc, epilogue, emit, patch, slow_pc, index);
    return;
  }
  if (!block_op_uses_gpr_cache(id) && !op_is_control(id)) {
    cache_flush(a, &emit->cache);
  }

  bool const delay_slot = (op->flags & BLOCK_OP_DELAY_SLOT) != 0;
  // A conditional branch keeps its fall-through in `next_pc` when not taken.
  // Other control ops store `next_pc` themselves; Bc2 leaves it untouched when
  // it does not branch, so it alone needs the fall-through restored up front.
  if (id == BlockOp::Bc2 && !delay_slot) {
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(pc + 8));
  }
  // A branch in a delay slot inherits the outer target from `next_pc`; an
  // ordinary conditional branch falls through to pc + 8.
  auto load_fallthrough = [&](x86::Gp dst) {
    if (delay_slot) {
      a.mov(dst, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
    } else {
      a.mov(dst, asmjit::imm(pc + 8));
    }
  };

  switch (id) {
  case BlockOp::Nop:
    break;
  case BlockOp::Sll:
  case BlockOp::Srl:
  case BlockOp::Sra:
    emit_cached_shift(a, &emit->cache, op, future, false);
    break;
  case BlockOp::Sllv:
  case BlockOp::Srlv:
  case BlockOp::Srav:
    emit_cached_shift(a, &emit->cache, op, future, true);
    break;
  case BlockOp::Addu:
    emit_cached_binary(a, &emit->cache, op, future, CachedAlu::Add);
    break;
  case BlockOp::Subu:
    emit_cached_binary(a, &emit->cache, op, future, CachedAlu::Sub);
    break;
  case BlockOp::Addiu:
    emit_cached_immediate(a, &emit->cache, op, future, CachedAlu::Add);
    break;
  case BlockOp::Add:
    emit_cached_checked_binary(a, op, pc, index, emit, CachedAlu::Add);
    break;
  case BlockOp::Sub:
    emit_cached_checked_binary(a, op, pc, index, emit, CachedAlu::Sub);
    break;
  case BlockOp::Addi:
    emit_cached_checked_immediate(a, op, pc, index, emit);
    break;
  case BlockOp::And:
    emit_cached_binary(a, &emit->cache, op, future, CachedAlu::And);
    break;
  case BlockOp::Or:
    emit_cached_binary(a, &emit->cache, op, future, CachedAlu::Or);
    break;
  case BlockOp::Xor:
    emit_cached_binary(a, &emit->cache, op, future, CachedAlu::Xor);
    break;
  case BlockOp::Nor:
    emit_cached_binary(a, &emit->cache, op, future, CachedAlu::Nor);
    break;
  case BlockOp::Slt:
    emit_cached_binary(a, &emit->cache, op, future, CachedAlu::Slt);
    break;
  case BlockOp::Sltu:
    emit_cached_binary(a, &emit->cache, op, future, CachedAlu::Sltu);
    break;
  case BlockOp::Slti:
    emit_cached_immediate(a, &emit->cache, op, future, CachedAlu::Slt);
    break;
  case BlockOp::Sltiu:
    emit_cached_immediate(a, &emit->cache, op, future, CachedAlu::Sltu);
    break;
  case BlockOp::Andi:
    emit_cached_immediate(a, &emit->cache, op, future, CachedAlu::And);
    break;
  case BlockOp::Ori:
    emit_cached_immediate(a, &emit->cache, op, future, CachedAlu::Or);
    break;
  case BlockOp::Xori:
    emit_cached_immediate(a, &emit->cache, op, future, CachedAlu::Xor);
    break;
  case BlockOp::Lui: {
    bool keep = (future & (1u << op->rt)) != 0;
    a.mov(x86::eax, asmjit::imm(op->aux << 16));
    cache_write(a, &emit->cache, op->rt, x86::eax, keep);
    break;
  }
  case BlockOp::Cop0: {
    u32 const rs = (u32)op->rs;
    u32 const rd = (u32)op->rd;
    if (rs == COP0_RS_MFC0) {
      if (rd == COP0_PRID) {
        a.mov(x86::eax, asmjit::imm(CPU_PRID_VALUE));
      } else {
        a.mov(x86::eax, cop0_dword(rd));
      }
      bool keep = (future & (1u << op->rt)) != 0;
      cache_write(a, &emit->cache, op->rt, x86::eax, keep);
    } else if (rs == COP0_RS_MTC0) {
      if (rd != COP0_PRID) {
        cache_read(a, &emit->cache, op->rt, x86::eax);
        if (rd == COP0_CAUSE) {
          a.mov(x86::ecx, cop0_dword(COP0_CAUSE));
          a.and_(x86::ecx, asmjit::imm(~(CAUSE_IP0 | CAUSE_IP1)));
          a.and_(x86::eax, asmjit::imm(CAUSE_IP0 | CAUSE_IP1));
          a.or_(x86::ecx, x86::eax);
          a.mov(cop0_dword(COP0_CAUSE), x86::ecx);
          emit_refresh_irq_pending(a);
        } else {
          a.mov(cop0_dword(rd), x86::eax);
          if (rd == COP0_SR) {
            emit_refresh_irq_pending(a);
          }
        }
      }
    } else {
      // RFE: current -> previous, previous -> old, old cleared.
      a.mov(x86::eax, cop0_dword(COP0_SR));
      a.mov(x86::ecx, x86::eax);
      a.and_(x86::eax, asmjit::imm(~COP0_SR_MODE_MASK));
      a.shr(x86::ecx, asmjit::imm(COP0_SR_MODE_SHIFT));
      a.and_(x86::ecx, asmjit::imm(COP0_SR_MODE_MASK));
      a.or_(x86::eax, x86::ecx);
      a.mov(cop0_dword(COP0_SR), x86::eax);
      emit_refresh_irq_pending(a);
    }
    break;
  }
  case BlockOp::Cop2: {
    emit_cop2_cold_check(a, op, pc, index, emit);
    u32 const rs = (u32)op->rs;
    u32 const rd = (u32)op->rd;
    if (rs >= COP2_RS_CMD) {
      cache_flush(a, &emit->cache);
#if defined(_WIN32)
      a.lea(x86::rcx, x86::qword_ptr(x86::rbx, (int32_t)JIT_GTE_OFFSET));
      a.mov(x86::edx, asmjit::imm(op->aux));
#else
      a.lea(x86::rdi, x86::qword_ptr(x86::rbx, (int32_t)JIT_GTE_OFFSET));
      a.mov(x86::esi, asmjit::imm(op->aux));
#endif
      a.mov(x86::rax, asmjit::imm((u64)(uintptr_t)&gte_execute));
      a.call(x86::rax);
      emit_add_cycles(a, gte_command_cycles(op->aux));
      break;
    }
    switch (rs) {
    case COP2_RS_MFC2:
      emit_gte_read_data(a, rd);
      emit_load_commit(a, op, &emit->cache, future);
      break;
    case COP2_RS_CFC2:
      emit_gte_read_control(a, rd);
      emit_load_commit(a, op, &emit->cache, future);
      break;
    case COP2_RS_MTC2:
      cache_read(a, &emit->cache, op->rt, x86::eax);
      emit_gte_write_data(a, rd);
      break;
    case COP2_RS_CTC2:
      cache_read(a, &emit->cache, op->rt, x86::eax);
      emit_gte_write_control(a, rd);
      break;
    default:
      break;
    }
    break;
  }
  case BlockOp::Mult:
  case BlockOp::Multu:
  case BlockOp::Div:
  case BlockOp::Divu: {
    bool const is_div = id == BlockOp::Div || id == BlockOp::Divu;
    bool const is_signed = id == BlockOp::Mult || id == BlockOp::Div;
    cache_read(a, &emit->cache, op->rs, x86::eax);
    cache_read(a, &emit->cache, op->rt, x86::ecx);
    if (!is_div) {
      if (is_signed) {
        a.imul(x86::ecx);
      } else {
        a.mul(x86::ecx);
      }
      a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, lo)), x86::eax);
      a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, hi)), x86::edx);
      // Magnitude thresholds for the documented 6/9/13-cycle rules.
      // ps1_docs/cpu/cpuspecifications.md
      cache_read(a, &emit->cache, op->rs, x86::eax);
      if (is_signed) {
        a.mov(x86::edx, x86::eax);
        a.sar(x86::edx, asmjit::imm(31));
        a.xor_(x86::eax, x86::edx);
        a.sub(x86::eax, x86::edx);
      }
      a.mov(x86::ecx, asmjit::imm(JIT_MUL_MEDIUM_CYCLES));
      a.mov(x86::edx, asmjit::imm(JIT_MUL_FAST_CYCLES));
      a.cmp(x86::eax, asmjit::imm(JIT_MULDIV_FAST_THRESHOLD));
      a.cmovbe(x86::ecx, x86::edx);
      a.mov(x86::edx, asmjit::imm(JIT_MUL_SLOW_CYCLES));
      a.cmp(x86::eax, asmjit::imm(JIT_MULDIV_MEDIUM_THRESHOLD));
      a.cmova(x86::ecx, x86::edx);
      a.mov(x86::rdx, JIT_CYCLES_REG);
      a.add(x86::rdx, x86::rcx);
      a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, muldiv_ready)), x86::rdx);
      break;
    }
    if (!is_signed) {
      asmjit::Label zero = a.new_label();
      asmjit::Label done = a.new_label();
      a.test(x86::ecx, x86::ecx);
      a.jz(zero);
      a.xor_(x86::edx, x86::edx);
      a.div(x86::ecx);
      a.jmp(done);
      a.bind(zero);
      a.mov(x86::edx, x86::eax);
      a.mov(x86::eax, asmjit::imm(0xFFFFFFFFu));
      a.bind(done);
    } else {
      asmjit::Label zero = a.new_label();
      asmjit::Label normal = a.new_label();
      asmjit::Label ovf = a.new_label();
      asmjit::Label neg = a.new_label();
      asmjit::Label done = a.new_label();
      a.test(x86::ecx, x86::ecx);
      a.jz(zero);
      a.cmp(x86::eax, asmjit::imm(0x80000000u));
      a.jne(normal);
      a.cmp(x86::ecx, asmjit::imm(0xFFFFFFFFu));
      a.je(ovf);
      a.bind(normal);
      a.cdq();
      a.idiv(x86::ecx);
      a.jmp(done);
      a.bind(zero);
      a.mov(x86::edx, x86::eax);
      a.test(x86::eax, x86::eax);
      a.js(neg);
      a.mov(x86::eax, asmjit::imm(0xFFFFFFFFu));
      a.jmp(done);
      a.bind(neg);
      a.mov(x86::eax, asmjit::imm(1));
      a.jmp(done);
      a.bind(ovf);
      a.mov(x86::eax, asmjit::imm(0x80000000u));
      a.xor_(x86::edx, x86::edx);
      a.bind(done);
    }
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, lo)), x86::eax);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, hi)), x86::edx);
    a.mov(x86::rdx, JIT_CYCLES_REG);
    a.add(x86::rdx, asmjit::imm(JIT_DIV_CYCLES));
    a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, muldiv_ready)), x86::rdx);
    break;
  }
  case BlockOp::Mfhi:
  case BlockOp::Mflo: {
    u32 offset = id == BlockOp::Mfhi ? offsetof(Cpu, hi) : offsetof(Cpu, lo);
    asmjit::Label ready = a.new_label();
    a.mov(x86::eax, x86::dword_ptr(x86::rbx, offset));
    a.mov(x86::rdx, x86::qword_ptr(x86::rbx, offsetof(Cpu, muldiv_ready)));
    // The interpreter checks readiness before it adds the mfhi/mflo fetch
    // cost. emit_common already added it, so take it back across the wait.
    emit_sub_cycles(a, op->fetch_cycles);
    a.cmp(x86::rdx, JIT_CYCLES_REG);
    a.jbe(ready);
    a.sub(x86::rdx, JIT_CYCLES_REG);
    a.add(JIT_CYCLES_REG, x86::rdx);
    a.bind(ready);
    emit_add_cycles(a, op->fetch_cycles);
    bool keep = (future & (1u << op->rd)) != 0;
    cache_write(a, &emit->cache, op->rd, x86::eax, keep);
    break;
  }
  case BlockOp::Mthi:
  case BlockOp::Mtlo: {
    u32 offset = id == BlockOp::Mthi ? offsetof(Cpu, hi) : offsetof(Cpu, lo);
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.mov(x86::dword_ptr(x86::rbx, offset), x86::eax);
    a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, muldiv_ready)),
          asmjit::imm(0));
    break;
  }
  case BlockOp::J:
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(op->aux));
    emit_branch_flags(a, 1);
    break;
  case BlockOp::Jal:
    a.mov(x86::ecx, asmjit::imm(pc + 8));
    cache_write(a, &emit->cache, JIT_RETURN_LINK_REG, x86::ecx, false);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(op->aux));
    emit_branch_flags(a, 1);
    break;
  case BlockOp::Beq:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    cache_read(a, &emit->cache, op->rt, x86::ecx);
    a.cmp(x86::eax, x86::ecx);
    a.mov(x86::ecx, asmjit::imm(op->aux));
    load_fallthrough(x86::edx);
    a.cmovne(x86::ecx, x86::edx);
    a.sete(x86::al);
    emit_branch_result(a, x86::ecx, x86::al);
    break;
  case BlockOp::Bne:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    cache_read(a, &emit->cache, op->rt, x86::ecx);
    a.cmp(x86::eax, x86::ecx);
    a.mov(x86::ecx, asmjit::imm(op->aux));
    load_fallthrough(x86::edx);
    a.cmovz(x86::ecx, x86::edx);
    a.setne(x86::al);
    emit_branch_result(a, x86::ecx, x86::al);
    break;
  case BlockOp::Blez:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.cmp(x86::eax, asmjit::imm(0));
    a.mov(x86::ecx, asmjit::imm(op->aux));
    load_fallthrough(x86::edx);
    a.cmovg(x86::ecx, x86::edx);
    a.setle(x86::al);
    emit_branch_result(a, x86::ecx, x86::al);
    break;
  case BlockOp::Bgtz:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.cmp(x86::eax, asmjit::imm(0));
    a.mov(x86::ecx, asmjit::imm(op->aux));
    load_fallthrough(x86::edx);
    a.cmovle(x86::ecx, x86::edx);
    a.setg(x86::al);
    emit_branch_result(a, x86::ecx, x86::al);
    break;
  case BlockOp::Regimm:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.test(x86::eax, x86::eax);
    if ((op->rt & 1u) != 0) {
      a.setns(x86::al);
    } else {
      a.sets(x86::al);
    }
    a.mov(x86::ecx, asmjit::imm(op->aux));
    load_fallthrough(x86::edx);
    a.test(x86::al, x86::al);
    a.cmovz(x86::ecx, x86::edx);
    if (op->writes_reg == JIT_RETURN_LINK_REG) {
      a.mov(x86::edx, asmjit::imm(pc + 8));
      cache_write(a, &emit->cache, JIT_RETURN_LINK_REG, x86::edx, false);
    }
    emit_branch_result(a, x86::ecx, x86::al);
    break;
  case BlockOp::Jr:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::eax);
    emit_branch_flags(a, 1);
    break;
  case BlockOp::Jalr:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.mov(x86::ecx, asmjit::imm(pc + 8));
    cache_write(a, &emit->cache, op->rd, x86::ecx, false);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::eax);
    emit_branch_flags(a, 1);
    break;
  case BlockOp::Bc2: {
    emit_cop2_cold_check(a, op, pc, index, emit);
    bool take = (op->rt & 1u) == 0;
    if (take) {
      a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
            asmjit::imm(op->aux));
    }
    emit_branch_flags(a, take ? 1 : 0);
    break;
  }
  default:
    NOTREACHED();
    break;
  }
  if (delay_slot && !op_is_control(id)) {
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)),
          asmjit::imm(0));
  }
}

void emit_helper_call(JitEncoder& a, u32 index, JitRegCache* cache) {
  cache_flush(a, cache);
  a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)), JIT_CYCLES_REG);
#if defined(_WIN32)
  a.mov(x86::rcx, x86::rbx);
  a.mov(x86::rdx, x86::rbp);
  a.mov(x86::r8, x86::r14);
  a.mov(x86::r9d, asmjit::imm(index));
#else
  a.mov(x86::rdi, x86::rbx);
  a.mov(x86::rsi, x86::rbp);
  a.mov(x86::rdx, x86::r14);
  a.mov(x86::ecx, asmjit::imm(index));
#endif
  a.mov(x86::rax, asmjit::imm((uint64_t)(uintptr_t)&cpu_jit_step_op));
  a.call(x86::rax);
  a.mov(JIT_CYCLES_REG, x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)));
}

static u32 block_call_return_pc(CachedBlock const* block) {
  if (block == nullptr || (block->flags & BLOCK_FLAG_ENDS_CALL) == 0 ||
      block->slot_index == BLOCK_NO_SLOT || block->slot_index == 0) {
    return 0;
  }
  return block->pc + 4u * (u32)(block->slot_index - 1u) + 8u;
}

// Resolves the next compiled block for the tail jump. The generated code has
// already checked the device boundary, deadline, and pending interrupt; this
// path handles the watch list, fetch eligibility, cache lookup, and the hot
// threshold fallback.
static void* chain_fail(CachedBlock* current) {
  if (current != nullptr) {
    current->jit_next_pc = 0;
    current->jit_next_pc2 = 0;
    current->jit_next_block = nullptr;
    current->jit_next_block2 = nullptr;
  }
  return nullptr;
}

static void* cpu_jit_chain(Cpu* cpu, Bus* bus, CodeCache* cache,
                           CachedBlock* current) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(cache);
  if (cache->jit == nullptr ||
      (current != nullptr && (current->flags & BLOCK_FLAG_WRITES_SR) != 0) ||
      cpu->exception_taken || bus->immediate || cpu->irq_pending != 0 ||
      cpu->in_delay_slot || cpu->next_pc != cpu->pc + 4 ||
      !bus_fetch_is_cacheable(bus, cpu->pc)) {
    return chain_fail(current);
  }

  CachedBlock* block = code_cache_lookup(
      cache, bus, cpu->pc, cache->jit_watch_pc, cache->jit_watch_count);
  if (block == nullptr) {
    return chain_fail(current);
  }
  if (block->jit_state == JitState::None &&
      !code_cache_compile_jit(cache, bus, block)) {
    return chain_fail(current);
  }
  if (block->jit_chain_entry == nullptr) {
    return chain_fail(current);
  }
  if (current != nullptr) {
    if (current->jit_next_pc != cpu->pc || current->jit_next_block != block) {
      current->jit_next_pc2 = current->jit_next_pc;
      current->jit_next_block2 = current->jit_next_block;
      current->jit_next_pc = cpu->pc;
      current->jit_next_block = block;
    }
    if ((current->flags & BLOCK_FLAG_ENDS_CALL) != 0) {
      // The call block's tail already pushed its return PC; retain the
      // resolved return block beside it for the return fast path.
      u32 const return_pc = block_call_return_pc(current);
      u32 const idx = (cache->jit_ras_top + JIT_RETURN_STACK_SLOTS - 1u) &
                      JIT_RAS_SLOT_MASK;
      if (return_pc != 0 && cache->jit_ras_pc[idx] == return_pc) {
        CachedBlock* return_block = code_cache_lookup(
            cache, bus, return_pc, cache->jit_watch_pc, cache->jit_watch_count);
        if (return_block != nullptr) {
          cache->jit_ras_block[idx] = return_block;
        }
      }
    }
  }
  return block->jit_chain_entry;
}

// Shared block prologue/epilogue/chain-resolver stubs. Per-block root entries
// are tiny trampolines that save r14, set it to the CachedBlock*, and jump to
// the shared prologue. Chained blocks keep the root frame; the block body is
// installed in CachedBlock::jit_body_entry. Every block tail jumps to the
// shared chain resolver, which returns through the shared epilogue. This keeps
// the per-block emitted code focused on guest instructions.
struct JitSharedStubs {
  void* root_entry;
  void* return_entry;
  void* chain_entry;
};

static void emit_shared_root(JitEncoder& a) {
  a.push(x86::rbx);
  a.push(x86::rbp);
  a.push(x86::r12);
  a.push(x86::r13);
  a.push(x86::r15);
  a.push(x86::rsi);
#if defined(_WIN32)
  a.push(x86::rdi);
#endif
  a.sub(x86::rsp, JIT_FRAME_SIZE);

#if defined(_WIN32)
  a.mov(x86::rbx, x86::rcx);
  a.mov(x86::rbp, x86::rdx);
  a.mov(x86::r15, x86::r8);
  a.mov(JIT_CYCLES_REG, x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)));
  a.mov(x86::qword_ptr(x86::rsp, JIT_START_CYCLES_OFFSET), JIT_CYCLES_REG);
  a.mov(x86::r13, x86::r9);
#else
  a.mov(x86::rbx, x86::rdi);
  a.mov(x86::rbp, x86::rsi);
  a.mov(x86::qword_ptr(x86::rsp, JIT_CACHE_STACK_OFFSET), x86::rdx);
  a.mov(JIT_CYCLES_REG, x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)));
  a.mov(x86::qword_ptr(x86::rsp, JIT_START_CYCLES_OFFSET), JIT_CYCLES_REG);
  a.mov(x86::r13, x86::rcx);
#endif

  // Load the guest-window base or the arena RAM fallback at run entry so the
  // shared prologue also covers hosts that could not create a window.
  asmjit::Label base_ready = a.new_label();
  a.mov(x86::r12, x86::qword_ptr(x86::rbp, offsetof(Bus, fastmem_base)));
  a.test(x86::r12, x86::r12);
  a.jnz(base_ready);
  a.mov(x86::r12, x86::qword_ptr(x86::rbp, offsetof(Bus, ram)));
  a.bind(base_ready);
  a.jmp(x86::qword_ptr(x86::r14, offsetof(CachedBlock, jit_body_entry)));
}

static void emit_shared_return(JitEncoder& a) {
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, in_delay_slot)), asmjit::imm(0));
  a.mov(x86::rax, JIT_CYCLES_REG);
  a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)), JIT_CYCLES_REG);
  a.sub(x86::rax, x86::qword_ptr(x86::rsp, JIT_START_CYCLES_OFFSET));
  a.add(x86::rsp, JIT_FRAME_SIZE);
#if defined(_WIN32)
  a.pop(x86::rdi);
#endif
  a.pop(x86::rsi);
  a.pop(x86::r15);
  a.pop(x86::r13);
  a.pop(x86::r12);
  a.pop(x86::rbp);
  a.pop(x86::rbx);
  // The per-block root trampoline saved the caller's r14 before installing
  // the block pointer.
  a.pop(x86::r14);
  a.ret();
}

// Cold boundary publication for the deferred block-end state. Deferred blocks
// leave the next target in `pc`; this restores the full architectural
// pc/next_pc/current_pc/delay state before returning to the runner or entering
// the C chain resolver.
static void emit_chain_publish_cold(JitEncoder& a) {
  a.mov(x86::eax, x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)));
  a.add(x86::eax, asmjit::imm(4));
  a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::eax);
  a.mov(x86::ecx, x86::dword_ptr(x86::r14, offsetof(CachedBlock, pc)));
  a.movzx(x86::edx, x86::byte_ptr(x86::r14, offsetof(CachedBlock, count)));
  a.shl(x86::edx, asmjit::imm(2));
  a.add(x86::ecx, x86::edx);
  a.sub(x86::ecx, asmjit::imm(4));
  a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, current_pc)), x86::ecx);
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, in_delay_slot)), asmjit::imm(0));
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(0));
}

static void emit_chain_dispatch(JitEncoder& a, asmjit::Label return_label) {
  asmjit::Label slow = a.new_label();
  asmjit::Label cold_return = a.new_label();
  asmjit::Label try_slot0 = a.new_label();
  asmjit::Label try_slot1 = a.new_label();
  a.cmp(JIT_CYCLES_REG, x86::r13);
  a.jae(cold_return);
  a.cmp(x86::dword_ptr(x86::rbx, offsetof(Cpu, irq_pending)), asmjit::imm(0));
  a.jne(cold_return);
#if defined(_WIN32)
  x86::Gp const cache_reg = x86::r15;
  a.test(cache_reg, cache_reg);
  a.jz(cold_return);
  a.cmp(x86::byte_ptr(cache_reg, offsetof(CodeCache, no_chain)),
        asmjit::imm(0));
  a.jne(cold_return);
#else
  x86::Gp const cache_reg = x86::r10;
  a.mov(cache_reg, x86::qword_ptr(x86::rsp, JIT_CACHE_STACK_OFFSET));
  a.test(cache_reg, cache_reg);
  a.jz(cold_return);
  a.cmp(x86::byte_ptr(cache_reg, offsetof(CodeCache, no_chain)),
        asmjit::imm(0));
  a.jne(cold_return);
#endif

  auto validate_candidate = [&](x86::Gp block, asmjit::Label fail) {
    a.cmp(x86::dword_ptr(block, offsetof(CachedBlock, pc)), x86::esi);
    a.jne(fail);
    // Direct accesses bake mirror/BIOS immediates from compile time.
    a.mov(x86::ecx, x86::dword_ptr(x86::rbp, offsetof(Bus, map_generation)));
    a.cmp(x86::dword_ptr(block, offsetof(CachedBlock, map_generation)),
          x86::ecx);
    a.jne(fail);
    a.cmp(x86::byte_ptr(block, offsetof(CachedBlock, count)), asmjit::imm(0));
    a.je(fail);
    a.mov(x86::rax,
          x86::qword_ptr(block, offsetof(CachedBlock, jit_chain_entry)));
    a.test(x86::rax, x86::rax);
    a.jz(fail);
  };

  a.mov(x86::esi, x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)));

  // A return block tries the shared return-address stack before the generic
  // successor slots. The prediction is only a hint: pc, liveness, mapping and
  // chain-entry checks still decide whether it may jump.
  a.movzx(x86::ecx, x86::byte_ptr(x86::r14, offsetof(CachedBlock, flags)));
  a.test(x86::ecx, asmjit::imm(BLOCK_FLAG_ENDS_RETURN));
  a.jz(try_slot0);
  a.mov(x86::edx, x86::dword_ptr(cache_reg, offsetof(CodeCache, jit_ras_top)));
  a.sub(x86::edx, asmjit::imm(1));
  a.and_(x86::edx, asmjit::imm(JIT_RAS_SLOT_MASK));
  a.mov(x86::ecx, x86::edx);
  a.shl(x86::ecx, asmjit::imm(JIT_RAS_PC_SHIFT));
  a.mov(x86::r11d, x86::dword_ptr(cache_reg, x86::rcx, 0,
                                  (int32_t)offsetof(CodeCache, jit_ras_pc)));
  a.cmp(x86::r11d, x86::esi);
  a.jne(try_slot0);
  a.mov(x86::ecx, x86::edx);
  a.shl(x86::ecx, asmjit::imm(JIT_RAS_BLOCK_SHIFT));
  a.mov(x86::r11, x86::qword_ptr(cache_reg, x86::rcx, 0,
                                 (int32_t)offsetof(CodeCache, jit_ras_block)));
  a.test(x86::r11, x86::r11);
  a.jz(try_slot0);
  validate_candidate(x86::r11, try_slot0);
  a.mov(x86::dword_ptr(cache_reg, offsetof(CodeCache, jit_ras_top)), x86::edx);
  a.jmp(x86::rax);

  a.bind(try_slot0);
  a.cmp(x86::dword_ptr(x86::r14, offsetof(CachedBlock, jit_next_pc)), x86::esi);
  a.jne(try_slot1);
  a.mov(x86::r11,
        x86::qword_ptr(x86::r14, offsetof(CachedBlock, jit_next_block)));
  a.test(x86::r11, x86::r11);
  a.jz(try_slot1);
  validate_candidate(x86::r11, try_slot1);
  a.jmp(x86::rax);

  a.bind(try_slot1);
  a.cmp(x86::dword_ptr(x86::r14, offsetof(CachedBlock, jit_next_pc2)),
        x86::esi);
  a.jne(slow);
  a.mov(x86::r11,
        x86::qword_ptr(x86::r14, offsetof(CachedBlock, jit_next_block2)));
  a.test(x86::r11, x86::r11);
  a.jz(slow);
  validate_candidate(x86::r11, slow);
  a.jmp(x86::rax);

  a.bind(slow);
  emit_chain_publish_cold(a);
#if defined(_WIN32)
  a.mov(x86::rcx, x86::rbx);
  a.mov(x86::rdx, x86::rbp);
  a.mov(x86::r8, x86::r15);
  a.mov(x86::r9, x86::r14);
#else
  a.mov(x86::rdi, x86::rbx);
  a.mov(x86::rsi, x86::rbp);
  a.mov(x86::rdx, x86::qword_ptr(x86::rsp, JIT_CACHE_STACK_OFFSET));
  a.mov(x86::rcx, x86::r14);
#endif
  a.mov(x86::rax, asmjit::imm((uint64_t)(uintptr_t)&cpu_jit_chain));
  a.call(x86::rax);
  a.test(x86::rax, x86::rax);
  a.jz(return_label);
  a.jmp(x86::rax);

  a.bind(cold_return);
  emit_chain_publish_cold(a);
  a.jmp(return_label);
}

static asmjit::Error jit_alloc_span(asmjit::JitRuntime& runtime, u32 size,
                                    asmjit::JitAllocator::Span* out_span) {
  return runtime.allocator().alloc(
      asmjit::Out<asmjit::JitAllocator::Span>(*out_span), size);
}

static asmjit::Error jit_write_span(asmjit::JitRuntime& runtime,
                                    asmjit::JitAllocator::Span& span,
                                    u8 const* code, u32 size) {
  return runtime.allocator().write(span, [&](asmjit::JitAllocator::Span& out) {
    if (out.rw() == nullptr) {
      return asmjit::Error::kInvalidState;
    }
    mem_copy(out.rw(), code, (iz)size);
    return asmjit::Error::kOk;
  });
}

static JitSharedStubs const* jit_shared_stubs() {
  static JitSharedStubs storage{};
  static JitSharedStubs const* stubs = []() -> JitSharedStubs const* {
    asmjit::JitRuntime& runtime = jit_runtime();
    JitEncoder encoder;
    asmjit::Label return_label = encoder.new_label();
    emit_shared_root(encoder);
    u32 const return_offset = (u32)encoder.offset();
    encoder.bind(return_label);
    emit_shared_return(encoder);
    u32 const chain_offset = (u32)encoder.offset();
    emit_chain_dispatch(encoder, return_label);
    if (!encoder.finalize()) {
      LOG_WARNING(Jit, "shared stubs encode failed");
      return nullptr;
    }
    u32 const stub_size = encoder.code_size();
    asmjit::JitAllocator::Span span;
    asmjit::Error err = jit_alloc_span(runtime, stub_size, &span);
    if (err != asmjit::Error::kOk) {
      LOG_WARNING(Jit, "shared stubs alloc failed: {}", (u32)err);
      return nullptr;
    }
    err = jit_write_span(runtime, span, encoder.data(), stub_size);
    if (err != asmjit::Error::kOk) {
      runtime.allocator().release(span.rx());
      LOG_WARNING(Jit, "shared stubs write failed: {}", (u32)err);
      return nullptr;
    }
    storage.root_entry = span.rx();
    storage.return_entry = (u8*)span.rx() + return_offset;
    storage.chain_entry = (u8*)span.rx() + chain_offset;
    return &storage;
  }();
  return stubs;
}

static void emit_ras_push(JitEncoder& a, u32 return_pc) {
  asmjit::Label skip = a.new_label();
  asmjit::Label keep = a.new_label();
#if defined(_WIN32)
  a.mov(x86::r11, x86::r15);
#else
  a.mov(x86::r11, x86::qword_ptr(x86::rsp, JIT_CACHE_STACK_OFFSET));
#endif
  a.test(x86::r11, x86::r11);
  a.jz(skip);
  a.mov(x86::eax, x86::dword_ptr(x86::r11, offsetof(CodeCache, jit_ras_top)));
  a.mov(x86::edx, x86::eax);
  a.shl(x86::edx, asmjit::imm(JIT_RAS_PC_SHIFT));
  a.mov(x86::ecx, x86::dword_ptr(x86::r11, x86::rdx, 0,
                                 (int32_t)offsetof(CodeCache, jit_ras_pc)));
  a.cmp(x86::ecx, asmjit::imm(return_pc));
  a.je(keep);
  a.mov(x86::dword_ptr(x86::r11, x86::rdx, 0,
                       (int32_t)offsetof(CodeCache, jit_ras_pc)),
        asmjit::imm(return_pc));
  a.mov(x86::edx, x86::eax);
  a.shl(x86::edx, asmjit::imm(JIT_RAS_BLOCK_SHIFT));
  a.mov(x86::qword_ptr(x86::r11, x86::rdx, 0,
                       (int32_t)offsetof(CodeCache, jit_ras_block)),
        asmjit::imm(0));
  a.bind(keep);
  a.add(x86::eax, asmjit::imm(1));
  a.and_(x86::eax, asmjit::imm(JIT_RAS_SLOT_MASK));
  a.mov(x86::dword_ptr(x86::r11, offsetof(CodeCache, jit_ras_top)), x86::eax);
  a.bind(skip);
}

void emit_block(JitEncoder& a, Bus const* bus, CachedBlock const* block,
                CachedOp const* ops, JitEmitState* emit, bool patch,
                JitContext const* jit) {
  emit->count = 0;
  emit->site_count = 0;
  emit->cold_count = 0;
  emit->side_exit_count = 0;
  emit->chain_offset = 0;
  emit->return_offset = 0;
  emit->total_ops = block->count;
  emit->block_tail = a.new_label();
  u32 future = 0;
  for (u32 i = block->count; i-- > 0;) {
    emit->future_reads[i] = future;
    for (u32 reg = 1; reg < JIT_GUEST_GPR_COUNT; reg++) {
      if (op_reads_reg(&ops[i], reg)) {
        future |= 1u << reg;
      }
    }
  }
  cache_clear(&emit->cache);
  asmjit::Label return_block = a.new_label();
  asmjit::Label chain_entry = a.new_label();

  JitSharedStubs const* shared = jit_shared_stubs();
  DCHECK(shared);
  // Root entry: save the caller's r14, install this block, and run the shared
  // prologue. Chained blocks reuse the root frame and jump straight to the
  // body below.
  a.push(x86::r14);
  a.mov(x86::r14, asmjit::imm((uint64_t)(uintptr_t)block));
  a.mov(x86::rax, asmjit::imm((uint64_t)(uintptr_t)shared->root_entry));
  a.jmp(x86::rax);

  // A chained block reuses the root block's register frame and start-cycle
  // slot; it only installs its own block pointer and clears the transient
  // exception flag that the previous block checked before chaining.
  a.bind(chain_entry);
  emit->chain_offset = (u32)a.offset();
  a.mov(x86::r14, asmjit::imm((uint64_t)(uintptr_t)block));
  // Chained blocks keep the next fetch address current and clear the
  // previous block's transient delay/exception flags in one 16-bit store. A
  // root entry runs here too, where next_pc already has the same value.
  a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
        asmjit::imm(block->pc + 4));
  a.mov(x86::word_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(0));

  for (u32 i = 0; i < block->count; i++) {
    CachedOp const* op = &ops[i];
    u32 pc = block->pc + 4 * i;
    bool const slow_pc = slow_pc_contains(jit, pc);
    bool prev_delayed_load = false;
    if (i > 0) {
      CachedOp const* prev = &ops[i - 1];
      prev_delayed_load = (prev->flags & BLOCK_OP_LOADS) != 0 &&
                          prev->load_mode == BLOCK_LOAD_DELAYED;
    }
    bool const inlinable = can_inline(op) && !prev_delayed_load;
    emit->inlined[i] = inlinable;

    if (i == 0 && inlinable) {
      // The first op may have to commit a load left pending by the
      // previous block. Keep the helper as the cold path.
      asmjit::Label fallback = a.new_label();
      asmjit::Label done = a.new_label();
      a.cmp(x86::byte_ptr(x86::rbx, offsetof(Cpu, pending_load) +
                                        offsetof(PendingLoad, valid)),
            asmjit::imm(0));
      a.jne(fallback);
      emit_inline(a, bus, op, pc, return_block, emit, patch, slow_pc, i);
      // The fallback helper starts from memory, so the merge point must
      // see an empty cache too. Spill the inline result first.
      cache_flush(a, &emit->cache);
      a.jmp(done);
      a.bind(fallback);
      cache_clear(&emit->cache);
      emit_helper_call(a, i, &emit->cache);
      a.test(x86::al, x86::al);
      a.jnz(return_block);
      a.bind(done);
    } else if (inlinable) {
      emit_inline(a, bus, op, pc, return_block, emit, patch, slow_pc, i);
    } else {
      // The helper derives its fetch address from `next_pc`. Ops before it
      // no longer advance that field, so restore it unless a preceding
      // branch already installed the delay-slot target.
      if (i > 0 && !op_is_control((BlockOp)ops[i - 1].id)) {
        a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
              asmjit::imm(pc + 4));
      }
      if ((BlockOp)op->id == BlockOp::Cop2 && op->rs >= COP2_RS_CMD) {
        cache_flush(a, &emit->cache);
        emit_gte_call(a, op->aux, pc);
        a.test(x86::al, x86::al);
        a.jz(return_block);
      } else {
        emit_helper_call(a, i, &emit->cache);
        a.test(x86::al, x86::al);
        a.jnz(return_block);
      }
    }

    if ((op->flags & BLOCK_OP_SIDE_EXIT) != 0) {
      DCHECK(emit->side_exit_count < (u32)countof(emit->side_exits));
      asmjit::Label exit = a.new_label();
      a.cmp(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)),
            asmjit::imm(0));
      a.jne(exit);
      JitSideExit& side = emit->side_exits[emit->side_exit_count++];
      side.label = exit;
      side.target = ops[i - 1].aux;
      side.current_pc = pc;
      side.cache = emit->cache;
    }
  }

  // Every normal block end spills the cached guest values before the
  // architectural pc/count state is published.
  cache_flush(a, &emit->cache);

  // Restore the architectural state. Blocks that can change execution mode
  // (WRITES_SR) return straight to the runner, so they publish the full state
  // here. Ordinary blocks leave a deferred target in `pc`; the shared chain
  // dispatch publishes next_pc/current_pc/delay state on cold exits and the
  // successor chain entry initializes next_pc after a successful hot jump.
  bool const has_control = block->slot_index != BLOCK_NO_SLOT;
  bool const last_is_slot = (u32)block->slot_index + 1u == (u32)block->count;
  bool const last_inlined = emit->inlined[block->count - 1];
  u32 const next_pc_value = block->pc + 4u * (u32)block->count;
  if ((block->flags & BLOCK_FLAG_WRITES_SR) != 0) {
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, in_delay_slot)),
          asmjit::imm(0));
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, current_pc)),
          asmjit::imm(block->pc + 4 * (u32)(block->count - 1)));
    if (has_control && last_is_slot && !last_inlined) {
      // The helper advanced pc/next_pc itself.
    } else if (has_control) {
      a.mov(x86::eax, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
      a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)), x86::eax);
      a.add(x86::eax, 4);
      a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::eax);
    } else {
      a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)),
            asmjit::imm(next_pc_value));
      a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
            asmjit::imm(next_pc_value + 4));
    }
    if (!op_is_control((BlockOp)ops[block->count - 1].id)) {
      a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(0));
    }
  } else if (has_control && last_is_slot && !last_inlined) {
    // A helper delay slot already left the branch target in `pc`.
  } else if (has_control) {
    // The inlined branch left its target in `next_pc`.
    a.mov(x86::eax, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)), x86::eax);
  } else {
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)),
          asmjit::imm(next_pc_value));
  }

  // A resumed slow access or scratch stub reaches the tail without re-running
  // the inline block-end pc normalization above; the helper already advanced
  // the architectural pc state.
  a.bind(emit->block_tail);

  if ((block->flags & BLOCK_FLAG_ENDS_CALL) != 0) {
    u32 const return_pc = block_call_return_pc(block);
    if (return_pc != 0) {
      emit_ras_push(a, return_pc);
    }
  }

  // Normal block end. Exception, device-store, delay-slot, and non-linear
  // exits already jump to the return path at their op; the block-end
  // normalization above establishes the architectural pc state. A block that
  // can change COP0 SR (including SR.IsC) must return to the runner so the
  // next execution mode is selected there; only the run deadline and chain
  // controls remain for other blocks.
  void* tail = (block->flags & BLOCK_FLAG_WRITES_SR) != 0 ? shared->return_entry
                                                          : shared->chain_entry;
  a.mov(x86::rax, asmjit::imm((uint64_t)(uintptr_t)tail));
  a.jmp(x86::rax);

  a.bind(return_block);
  emit->return_offset = (u32)a.offset();
  a.mov(x86::rax, asmjit::imm((uint64_t)(uintptr_t)shared->return_entry));
  a.jmp(x86::rax);

  // Taken paths of extended conditional branches. The fall-through path
  // stayed inline; a taken branch spills the register cache and returns to
  // the scheduler at its target.
  for (u32 i = 0; i < emit->side_exit_count; i++) {
    JitSideExit& side = emit->side_exits[i];
    a.bind(side.label);
    JitRegCache saved = emit->cache;
    emit->cache = side.cache;
    cache_flush(a, &emit->cache);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, current_pc)),
          asmjit::imm(side.current_pc));
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)),
          asmjit::imm(side.target));
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(side.target + 4));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(0));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, in_delay_slot)),
          asmjit::imm(0));
    a.jmp(return_block);
    emit->cache = saved;
  }

  // Out-of-line slow and scratch stubs. A fault handler patches the matching
  // slot to jump to the slow stub; a valid scratchpad fault patches to the
  // direct host-pointer stub, which re-checks the range and falls back to the
  // slow stub otherwise. Both resume the block when the access completes and
  // only return to the scheduler on an exception or immediate device boundary.
  for (u32 i = 0; i < emit->count; i++) {
    JitStub& stub = emit->stubs[i];
    a.bind(stub.label);
    stub.stub_offset = (u32)a.offset();
    JitRegCache saved = emit->cache;
    cache_restore_mapping(&emit->cache, stub.cache_guest, stub.cache_dirty);
    emit_slow_memory_stub(a, stub, return_block, emit);
    emit->cache = saved;
    if (stub.has_scratch_stub) {
      u32 const stub_width = stub.size_sign & 7u;
      bool const stub_sign = (stub.size_sign & 8u) != 0;
      stub.scratch_stub_offset = (u32)a.offset();
      emit_scratch_stub(a, stub, stub.commit_label, stub_width, stub_sign);
    } else {
      stub.scratch_stub_offset = stub.stub_offset;
    }
  }

  // Cold exits for CU2-disabled COP2 operations. The hot path checks CU2 and
  // branches here; the shared helper raises the exception and ends the block.
  for (u32 i = 0; i < emit->cold_count; i++) {
    JitColdExit& cold = emit->cold_exits[i];
    a.bind(cold.label);
    emit->cache = cold.cache;
    // emit_inline already charged the op's fetch cycles before entering the
    // hot path; the shared helper step charges them again itself.
    emit_sub_cycles(a, cold.op->fetch_cycles);
    emit_helper_call(a, cold.index, &emit->cache);
    a.jmp(return_block);
  }
}

static JitCallsite* find_callsite(JitContext* jit, u8* host_pc,
                                  JitSpan** out_span) {
  for (u32 i = 0; i < jit->span_count; i++) {
    JitSpan* span = &jit->spans[i];
    if (span->retired) {
      continue;
    }
    if (host_pc < span->rx || host_pc >= span->rx + span->size) {
      continue;
    }
    for (u32 j = 0; j < span->site_count; j++) {
      JitCallsite* site = &jit->sites[span->site_start + j];
      if (host_pc == span->rx + site->access_offset) {
        *out_span = span;
        return site;
      }
    }
    return nullptr;
  }
  return nullptr;
}

// Turns the callsite's slot into `jmp rel32` to its checked stub. The slot is
// written through the dual-mapped writable alias, so the handler never changes
// page protection. Returns the slot address to resume at.
static u8* patch_callsite(JitContext* jit, JitSpan* span, JitCallsite* site,
                          u32 stub_offset) {
  u8* slot = span->rw + site->slot_offset;
  if (slot == nullptr) {
    return nullptr;
  }
  if (slot[0] == JIT_JMP_REL32_OPCODE) {
    return span->rx + site->slot_offset;
  }
  u8* stub = span->rx + stub_offset;
  int32_t rel =
      (int32_t)(stub - (span->rx + site->slot_offset + JIT_PATCH_SLOT_SIZE));
  slot[0] = JIT_JMP_REL32_OPCODE;
  slot[1] = (u8)rel;
  slot[2] = (u8)((u32)rel >> 8);
  slot[3] = (u8)((u32)rel >> 16);
  slot[4] = (u8)((u32)rel >> 24);
  jit->patch_count++;
  return span->rx + site->slot_offset;
}

// Shared by the platform handlers. Returns the slot to resume at, or null when
// the fault is not one of this machine's patched accesses.
static u8* handle_fault(u8* host_pc, u8* fault_addr, bool write) {
  // A store into protected low RAM is how the adaptive write tracker learns
  // that the fast chain path is no longer safe. Unprotect and let the faulting
  // store retry unchanged; no JIT callsite is patched.
  if (write && !t_fault.in_handler) {
    t_fault.in_handler = true;
    bool const low_ram = bus_low_ram_handle_fault(fault_addr);
    t_fault.in_handler = false;
    if (low_ram) {
      return host_pc;
    }
  }
  JitFaultState& state = t_fault;
  if (state.jit == nullptr || state.in_handler || state.base == nullptr ||
      state.size <= 0) {
    return nullptr;
  }
  if (fault_addr < state.base || fault_addr >= state.base + state.size) {
    return nullptr;
  }
  JitSpan* span = nullptr;
  JitCallsite* site = find_callsite(state.jit, host_pc, &span);
  if (site == nullptr || (site->is_write != 0) != write) {
    return nullptr;
  }
  u32 const guest_va = (u32)(fault_addr - state.base);
  bool const scratchpad = is_scratchpad_guest_va(guest_va);
  state.in_handler = true;
  u8* resume = patch_callsite(state.jit, span, site,
                              scratchpad ? site->scratch_stub_offset
                                         : site->stub_offset);
  if (resume != nullptr && !scratchpad) {
    slow_pc_mark(state.jit, site->guest_pc);
  }
  state.in_handler = false;
  return resume;
}

#if defined(_WIN32)
static LONG CALLBACK jit_fault_handler(EXCEPTION_POINTERS* info) {
  EXCEPTION_RECORD* record = info ? info->ExceptionRecord : nullptr;
  CONTEXT* context = info ? info->ContextRecord : nullptr;
  if (record == nullptr || context == nullptr ||
      record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  ULONG_PTR mode = record->ExceptionInformation[0];
  if (mode != 0 && mode != 1) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  u8* address = (u8*)(uintptr_t)record->ExceptionInformation[1];
  u8* pc = (u8*)(uintptr_t)context->Rip;
  u8* resume = handle_fault(pc, address, mode == 1);
  if (resume == nullptr) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  context->Rip = (DWORD64)(uintptr_t)resume;
  return EXCEPTION_CONTINUE_EXECUTION;
}

static bool install_fault_handler() {
  static bool installed =
      AddVectoredExceptionHandler(1, jit_fault_handler) != nullptr;
  return installed;
}
#elif defined(__linux__)
static struct sigaction g_previous_sigsegv;

static void jit_fault_handler(int sig, siginfo_t* info, void* raw) {
  ucontext_t* context = (ucontext_t*)raw;
  u8* address = info ? (u8*)info->si_addr : nullptr;
  u8* pc = (u8*)(uintptr_t)context->uc_mcontext.gregs[REG_RIP];
  bool write = (context->uc_mcontext.gregs[REG_ERR] & 0x2) != 0;
  u8* resume = handle_fault(pc, address, write);
  if (resume != nullptr) {
    context->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)resume;
    return;
  }
  if ((g_previous_sigsegv.sa_flags & SA_SIGINFO) != 0 &&
      g_previous_sigsegv.sa_sigaction != nullptr) {
    g_previous_sigsegv.sa_sigaction(sig, info, raw);
    return;
  }
  if (g_previous_sigsegv.sa_handler != SIG_DFL &&
      g_previous_sigsegv.sa_handler != SIG_IGN) {
    g_previous_sigsegv.sa_handler(sig);
    return;
  }
  signal(SIGSEGV, SIG_DFL);
  raise(SIGSEGV);
}

static bool install_fault_handler() {
  static bool installed = [] {
    struct sigaction action = {};
    action.sa_sigaction = jit_fault_handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGSEGV, &action, &g_previous_sigsegv) == 0;
  }();
  return installed;
}
#else
static bool install_fault_handler() { return false; }
#endif

static void jit_bind(void* ctx, Bus* bus) {
  DCHECK(ctx);
  DCHECK(bus);
  t_fault.jit = (JitContext*)ctx;
  t_fault.base = bus->fastmem_base;
  t_fault.size = (bus->window && bus->fastmem_base) ? bus->window->size : 0;
  t_fault.in_handler = false;
}

static void jit_unbind(void* ctx) {
  if (t_fault.jit == ctx) {
    t_fault.jit = nullptr;
    t_fault.base = nullptr;
    t_fault.size = 0;
    t_fault.in_handler = false;
  }
}

static void jit_clear_slow(void* ctx) {
  if (ctx != nullptr) {
    JitContext* jit = (JitContext*)ctx;
    if (jit->slow_table != nullptr && jit->slow_table_capacity != 0) {
      mem_zero(jit->slow_table, (iz)sizeof(u32) * (iz)jit->slow_table_capacity);
    }
    jit->slow_pc_count = 0;
  }
}

} // namespace

static void* jit_compile(void* ctx, Bus* bus, CachedBlock* block) {
  DCHECK(bus);
  JitContext* jit = (JitContext*)ctx;
  DCHECK(jit);
  DCHECK(block);
  block->jit_chain_entry = nullptr;
  block->jit_body_entry = nullptr;
  if (jit_shared_stubs() == nullptr) {
    return nullptr;
  }
  asmjit::JitRuntime& runtime = jit_runtime();
  JitEncoder& a = jit_encoder_scratch();
  a.reset();

  // Decode the guest instruction words directly into a compiler-local op
  // buffer instead of consuming the persistent cached-op IR.
  CachedOp local_ops[BLOCK_MAX_OPS];
  code_cache_decode_jit_ops(bus, block, local_ops);

  JitEmitState emit;
  emit_block(a, bus, block, local_ops, &emit, jit->fault_handler, jit);
  if (!a.finalize()) {
    LOG_WARNING(Jit, "block encode failed");
    return nullptr;
  }
  u32 const code_size = a.code_size();

  if (jit->span_count >= JIT_MAX_SPANS ||
      jit->site_count + emit.site_count > JIT_MAX_SITES ||
      emit.site_count > JIT_MAX_SITE_COUNT) {
    return nullptr;
  }
  jit_grow_spans(jit, jit->span_count + 1);
  jit_grow_sites(jit, jit->site_count + emit.site_count);

  asmjit::JitAllocator::Span span;
  asmjit::Error err = jit_alloc_span(runtime, code_size, &span);
  if (err != asmjit::Error::kOk) {
    LOG_WARNING(Jit, "span alloc failed: {}", (u32)err);
    return nullptr;
  }

  err = jit_write_span(runtime, span, a.data(), code_size);
  if (err != asmjit::Error::kOk) {
    runtime.allocator().release(span.rx());
    LOG_WARNING(Jit, "span write failed: {}", (u32)err);
    return nullptr;
  }

  // Publish the chain entry only after every allocation and capacity check
  // succeeds. A rejected block keeps a null chain entry so the generated
  // code cannot jump into a released span. Low-RAM blocks may chain while
  // their window views are protected read-only; otherwise the C resolver
  // must revalidate their words through the cache lookup first.
  bool chain_entry_ok = true;
  if ((block->flags & BLOCK_FLAG_LOW_RAM) != 0) {
    chain_entry_ok = bus_low_ram_protect(bus);
  }
  block->jit_chain_entry =
      chain_entry_ok ? (u8*)span.rx() + emit.chain_offset : nullptr;
  block->jit_body_entry = (u8*)span.rx() + emit.chain_offset;

  u32 const site_start = jit->site_count;
  auto add_site = [&](JitStub const& stub, u32 slot_offset, u32 access_offset,
                      bool is_write) {
    JitCallsite& site = jit->sites[jit->site_count++];
    site.access_offset = access_offset;
    site.slot_offset = slot_offset;
    site.stub_offset = stub.stub_offset;
    site.scratch_stub_offset = stub.scratch_stub_offset;
    site.guest_pc = stub.guest_pc;
    site.is_write = is_write ? 1u : 0u;
  };
  for (u32 i = 0; i < emit.count; i++) {
    JitStub const& stub = emit.stubs[i];
    add_site(stub, stub.slot_offset, stub.access_offset,
             !stub.has_second_site && stub.is_store);
    if (stub.has_second_site) {
      add_site(stub, stub.slot_offset2, stub.access_offset2, true);
    }
  }

  JitSpan& info = jit->spans[jit->span_count++];
  info.rx = (u8*)span.rx();
  info.rw = (u8*)span.rw();
  info.size = code_size;
  info.site_start = site_start;
  info.site_count = emit.site_count;
  info.retired = false;
  block->jit_span_rx = info.rx;
  jit->compile_count++;
  return span.rx();
}

static void jit_flush(void* ctx) {
  JitContext* jit = (JitContext*)ctx;
  if (jit == nullptr) {
    return;
  }
  for (u32 i = 0; i < jit->span_count; i++) {
    jit_runtime().allocator().release(jit->spans[i].rx);
  }
  jit->span_count = 0;
  jit->site_count = 0;
  jit->retired_count = 0;
}

static void jit_retire(void* ctx, void* span_rx) {
  JitContext* jit = (JitContext*)ctx;
  if (jit == nullptr || span_rx == nullptr) {
    return;
  }
  for (u32 i = 0; i < jit->span_count; i++) {
    JitSpan& span = jit->spans[i];
    if (span.rx == (u8*)span_rx && !span.retired) {
      span.retired = true;
      jit->retired_count++;
      return;
    }
  }
}

// Releases retired spans and compacts the span/site registries in place.
// Only call where no JIT code is executing: spans are identified by their RX
// base, which compaction preserves, so block span pointers stay valid.
static void jit_reclaim(void* ctx) {
  JitContext* jit = (JitContext*)ctx;
  if (jit == nullptr || jit->retired_count == 0) {
    return;
  }
  u32 out_span = 0;
  u32 out_site = 0;
  for (u32 i = 0; i < jit->span_count; i++) {
    JitSpan span = jit->spans[i];
    if (span.retired) {
      jit_runtime().allocator().release(span.rx);
      continue;
    }
    if (span.site_count != 0 && span.site_start != out_site) {
      mem_move(&jit->sites[out_site], &jit->sites[span.site_start],
               (iz)span.site_count * (iz)sizeof(JitCallsite));
    }
    span.site_start = out_site;
    JitSpan& dst = jit->spans[out_span++];
    dst.rx = span.rx;
    dst.rw = span.rw;
    dst.size = span.size;
    dst.packed = span.packed;
    out_site += span.site_count;
  }
  jit->span_count = out_span;
  jit->site_count = out_site;
  jit->retired_count = 0;
}

bool jit_host_supported() { return asmjit::Environment::host().is_arch_x64(); }

u64 jit_compile_count(JitBackend* jit) {
  if (jit == nullptr || jit->ctx == nullptr) {
    return 0;
  }
  return ((JitContext*)jit->ctx)->compile_count;
}

u64 jit_patch_count(JitBackend* jit) {
  if (jit == nullptr || jit->ctx == nullptr) {
    return 0;
  }
  return ((JitContext*)jit->ctx)->patch_count;
}

JitBackend* jit_create(Arena* arena) {
  CHECK(arena);
  JitContext* ctx = push_struct(arena, JitContext);
  ctx->arena = arena;
  ctx->fault_handler = install_fault_handler();

  JitBackend* jit = push_struct(arena, JitBackend);
  jit->ctx = ctx;
  jit->compile = jit_compile;
  jit->flush = jit_flush;
  jit->bind = jit_bind;
  jit->unbind = jit_unbind;
  jit->clear_slow = jit_clear_slow;
  jit->retire = jit_retire;
  jit->reclaim = jit_reclaim;
  return jit;
}
