#include "jit.h"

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

asmjit::JitRuntime& jit_runtime() {
  // Keep a writable alias for the fastmem change's patch slots.
  static asmjit::JitAllocator::CreateParams params = [] {
    asmjit::JitAllocator::CreateParams value{
        .options = asmjit::JitAllocatorOptions::kUseDualMapping,
    };
    return value;
  }();
  static asmjit::JitRuntime runtime(&params);
  return runtime;
}

// One reusable assembler per host thread. Block compilation is not reentrant,
// and asmjit's reinit() keeps the CodeHolder buffers/labels alive between
// blocks so compiling a cold block does not reconstruct the assembler arena.
struct JitScratch {
  asmjit::CodeHolder code;
  x86::Assembler assembler;
  bool initialized;

  JitScratch() : code(), assembler(nullptr), initialized(false) {}
};

JitScratch& jit_scratch() {
  static thread_local JitScratch scratch;
  return scratch;
}

#if defined(_WIN32)
inline constexpr u32 JIT_FRAME_SIZE =
    48; // 32 shadow, 8 store arg, 8 start cycles
inline constexpr u32 JIT_START_CYCLES_OFFSET = 40;
inline x86::Gp const JIT_CYCLES_REG = x86::rdi;
#else
// SysV keeps the code-cache pointer in the root frame so r15 can carry the
// cycle total across chained blocks.
inline constexpr u32 JIT_FRAME_SIZE = 24;
inline constexpr u32 JIT_START_CYCLES_OFFSET = 0;
inline constexpr u32 JIT_CACHE_STACK_OFFSET = 8;
inline x86::Gp const JIT_CYCLES_REG = x86::r15;
#endif

// Per-machine executable spans. `cpu_run_until` retires the whole list when
// the bus code generation changes; other machines' code is untouched.
inline constexpr u32 JIT_MAX_SPANS = 32768;
inline constexpr u32 JIT_MAX_SITES = 131072;
inline constexpr u32 JIT_MAX_SLOW_PCS = 4096;
inline constexpr u32 JIT_PATCH_SLOT_SIZE = 5;

// One dynamic memory access. The fault handler matches the host PC against
// `access` and patches `slot` to jump to `stub`; the stub redoes the access on
// the checked path and jumps to the op's continuation.
struct JitCallsite {
  u32 access_offset;
  u32 slot_offset;
  u32 stub_offset;
  u32 guest_pc;
  union {
    u32 packed;
    BitField<0, 3, u32> width; // access width in bytes: 1, 2, or 4
    BitField<3, 1, u32> sign;
    BitField<4, 1, u32> is_write;
    BitField<5, 5, u32> dst;
    BitField<10, 2, u32> load_mode;
  };
};

static_assert(sizeof(JitCallsite) == 20, "JitCallsite packing changed size");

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
  JitSpan spans[JIT_MAX_SPANS];
  u32 span_count;
  u64 compile_count;
  u64 patch_count;
  JitCallsite sites[JIT_MAX_SITES];
  u32 site_count;
  u32 slow_pcs[JIT_MAX_SLOW_PCS];
  u32 slow_pc_count;
  u32 retired_count;
  bool fault_handler;
};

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

// Guest PCs that have faulted through the window. A recompiled block emits the
// checked path for these instead of a fresh direct access, so a flush does not
// cause a second fault storm. Cleared when the bus mapping changes.
bool slow_pc_contains(JitContext const* jit, u32 pc) {
  for (u32 i = 0; i < jit->slow_pc_count; i++) {
    if (jit->slow_pcs[i] == pc) {
      return true;
    }
  }
  return false;
}

void slow_pc_mark(JitContext* jit, u32 pc) {
  if (jit->slow_pc_count >= JIT_MAX_SLOW_PCS || slow_pc_contains(jit, pc)) {
    return;
  }
  jit->slow_pcs[jit->slow_pc_count++] = pc;
}

bool can_inline(BlockOp op) {
  switch (op) {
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
  case BlockOp::Lw:
  case BlockOp::Lbu:
  case BlockOp::Lhu:
  case BlockOp::Sb:
  case BlockOp::Sh:
  case BlockOp::Sw:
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
void emit_common(x86::Assembler& a, CachedOp const* op, u32 pc) {
  (void)pc;
  if (op->fetch_cycles != 0) {
    a.add(JIT_CYCLES_REG, asmjit::imm((u64)op->fetch_cycles));
  }
}

// Integer loads and stores. With a guest window, RAM and BIOS accesses go
// straight to `[r12 + rax]`; without one, the phase-3 software RAM path stays.
// Everything else, including a misaligned access and a BIOS store, goes to the
// C handler so faults and device side effects keep the interpreter's order.
// ps1_docs/system/memorymap.md
static void emit_direct_load(x86::Assembler& a, u32 width, bool sign,
                             x86::Gp index) {
  x86::Mem mem = x86::ptr(x86::r12, index);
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

struct JitRegCache;
static void cache_read(x86::Assembler& a, JitRegCache* cache, u32 guest,
                       x86::Gp scratch);

static void emit_gte_read_data(x86::Assembler& a, u32 reg);
static void emit_gte_write_data(x86::Assembler& a, u32 reg);

static u32 emit_direct_store(x86::Assembler& a, JitRegCache* cache,
                             CachedOp const* op, u32 width, x86::Gp index) {
  if ((BlockOp)op->id == BlockOp::Swc2) {
    emit_gte_read_data(a, op->rt);
    a.mov(x86::ecx, x86::eax);
  } else {
    cache_read(a, cache, op->rt, x86::ecx);
  }
  u32 offset = (u32)a.offset();
  x86::Mem mem = x86::ptr(x86::r12, index);
  mem.set_size(width);
  if (width == 1) {
    a.mov(mem, x86::cl);
  } else if (width == 2) {
    a.mov(mem, x86::cx);
  } else {
    a.mov(mem, x86::ecx);
  }
  return offset;
}



// The checked BIOS data cost changes with COM_DELAY, so read it at run time.
static void emit_bios_data_cost(x86::Assembler& a) {
  a.movzx(x86::ecx, x86::byte_ptr(x86::rbp, offsetof(Bus, bios_cycles)));
  a.dec(x86::ecx);
  a.add(JIT_CYCLES_REG, x86::rcx);
}

struct JitRegCache;
static void cache_write(x86::Assembler& a, JitRegCache* cache, u32 guest,
                        x86::Gp value, bool keep);

static void emit_load_commit(x86::Assembler& a, CachedOp const* op,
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

static void emit_memory_load_commit(x86::Assembler& a, CachedOp const* op,
                                    JitRegCache* cache, u32 future_reads) {
  if ((BlockOp)op->id == BlockOp::Lwc2) {
    emit_gte_write_data(a, op->rt);
  } else {
    emit_load_commit(a, op, cache, future_reads);
  }
}

inline constexpr u32 JIT_GPR_CACHE_SLOTS = 4;

struct JitStub {
  asmjit::Label label;
  CachedOp const* op;
  u32 guest_pc;
  u32 index;
  u32 slot_offset;
  u32 access_offset;
  u32 stub_offset;
  u32 size_sign;
  u8 cache_guest[JIT_GPR_CACHE_SLOTS];
  u8 cache_dirty[JIT_GPR_CACHE_SLOTS];
  bool is_store;
};

// Block-local guest register cache. Four volatile registers hold the values
// that are read again before the next memory access, branch, helper, or block
// boundary. Values that cross one of those boundaries stay in Cpu::gpr[].
inline x86::Gp const JIT_GPR_CACHE_HOSTS[JIT_GPR_CACHE_SLOTS] = {
    x86::r8d, x86::r9d, x86::r10d, x86::r11d};

struct JitRegCache {
  u8 guest[JIT_GPR_CACHE_SLOTS];
  bool dirty[JIT_GPR_CACHE_SLOTS];
  u8 last_use[JIT_GPR_CACHE_SLOTS];
  u8 tick;
};

static void cache_clear(JitRegCache* cache) {
  for (u32 i = 0; i < JIT_GPR_CACHE_SLOTS; i++) {
    cache->guest[i] = 0xFF;
    cache->dirty[i] = false;
    cache->last_use[i] = 0;
  }
  cache->tick = 0;
}

static int cache_find(JitRegCache const* cache, u32 guest) {
  for (u32 i = 0; i < JIT_GPR_CACHE_SLOTS; i++) {
    if (cache->guest[i] == guest) {
      return (int)i;
    }
  }
  return -1;
}

static void cache_spill_slot(x86::Assembler& a, JitRegCache* cache, u32 slot) {
  if (cache->guest[slot] != 0xFF && cache->dirty[slot]) {
    a.mov(x86::dword_ptr(x86::rbx, (u32)cache->guest[slot] * 4),
          JIT_GPR_CACHE_HOSTS[slot]);
    cache->dirty[slot] = false;
  }
}

static void cache_spill_dirty(x86::Assembler& a, JitRegCache* cache) {
  for (u32 i = 0; i < JIT_GPR_CACHE_SLOTS; i++) {
    cache_spill_slot(a, cache, i);
  }
}

static void cache_flush(x86::Assembler& a, JitRegCache* cache) {
  cache_spill_dirty(a, cache);
  cache_clear(cache);
}

static u32 cache_alloc(x86::Assembler& a, JitRegCache* cache) {
  for (u32 i = 0; i < JIT_GPR_CACHE_SLOTS; i++) {
    if (cache->guest[i] == 0xFF) {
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
  cache->guest[victim] = 0xFF;
  return victim;
}

// Reads a guest register into an explicit scratch register. A cached value is
// copied so an in-place ALU result cannot corrupt another live register.
static void cache_read(x86::Assembler& a, JitRegCache* cache, u32 guest,
                       x86::Gp scratch) {
  if (guest == 0) {
    a.xor_(scratch, scratch);
    return;
  }
  int slot = cache_find(cache, guest);
  if (slot >= 0) {
    a.mov(scratch, JIT_GPR_CACHE_HOSTS[(u32)slot]);
    cache->last_use[slot] = ++cache->tick;
    return;
  }
  a.mov(scratch, x86::dword_ptr(x86::rbx, guest * 4));
}

static void cache_write(x86::Assembler& a, JitRegCache* cache, u32 guest,
                        x86::Gp value, bool keep) {
  if (guest == 0) {
    return;
  }
  int slot = cache_find(cache, guest);
  if (!keep) {
    if (slot >= 0) {
      cache->guest[slot] = 0xFF;
      cache->dirty[slot] = false;
    }
    a.mov(x86::dword_ptr(x86::rbx, guest * 4), value);
    return;
  }
  if (slot < 0) {
    slot = (int)cache_alloc(a, cache);
  }
  a.mov(JIT_GPR_CACHE_HOSTS[(u32)slot], value);
  cache->guest[slot] = (u8)guest;
  cache->dirty[slot] = true;
  cache->last_use[slot] = ++cache->tick;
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
  u32 count;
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

void emit_helper_call(x86::Assembler& a, u32 index, JitRegCache* cache);

// A memory access that cannot take the direct path is executed by the shared
// cached-op helper and ends the block. The JIT already charged the fetch cost
// through emit_common, so take it back before the helper charges the op again.
static void emit_slow_memory(x86::Assembler& a, CachedOp const* op, u32 pc,
                             u32 index, asmjit::Label return_block,
                             JitEmitState* emit) {
  if (op->fetch_cycles != 0) {
    a.sub(JIT_CYCLES_REG, asmjit::imm((u64)op->fetch_cycles));
  }
  cache_flush(a, &emit->cache);
  a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)), asmjit::imm(pc));
  if ((op->flags & BLOCK_OP_DELAY_SLOT) == 0) {
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(pc + 4));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(0));
  }
  emit_helper_call(a, index, &emit->cache);
  a.jmp(return_block);
}

void emit_memory(x86::Assembler& a, Bus const* bus, CachedOp const* op, u32 pc,
                 asmjit::Label epilogue, JitEmitState* emit, bool patch,
                 bool slow_pc, u32 index) {
  BlockOp id = (BlockOp)op->id;
  bool is_store = id == BlockOp::Sb || id == BlockOp::Sh ||
                  id == BlockOp::Sw || id == BlockOp::Swc2;
  u32 width = 4;
  bool sign = false;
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
    width = 4;
    break;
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
  u32 size_sign = width | (sign ? 8u : 0u);
  bool const fastmem = bus->fastmem_base != nullptr;

  // A zero base register makes the guest address a compile-time constant.
  // Ask the bus once; a mapped address skips the patch slot and alignment
  // test, and anything else takes the checked path directly.
  if (fastmem && op->rs == 0) {
    u32 addr = (u32)op->aux;
    if (!slow_pc && bus_can_fastmem(bus, addr, width, is_store)) {
      a.mov(x86::edx, asmjit::imm(addr));
      if (is_store) {
        (void)emit_direct_store(a, &emit->cache, op, width, x86::rdx);
      } else {
        emit_direct_load(a, width, sign, x86::rdx);
        if ((addr & 0x1F000000u) != 0) {
          emit_bios_data_cost(a);
        } else {
          // RAM data cost is 7 cycles; the fetch is already counted.
          a.add(JIT_CYCLES_REG, asmjit::imm(6));
        }
        emit_memory_load_commit(a, op, &emit->cache, emit->future_reads[index]);
      }
      return;
    }
    emit_slow_memory(a, op, pc, index, epilogue, emit);
    return;
  }

  if (fastmem) {
    if (!patch || slow_pc) {
      emit_slow_memory(a, op, pc, index, epilogue, emit);
      return;
    }

    // One out-of-line slow path serves both the alignment/misalignment branch
    // and the fault handler's patched jump slot.
    asmjit::Label slow = a.new_label();
    asmjit::Label commit;
    if (!is_store) {
      commit = a.new_label();
    }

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
    u32 slot_offset = (u32)a.offset();
    for (u32 i = 0; i < JIT_PATCH_SLOT_SIZE; i++) {
      a.nop();
    }
    u32 access_offset;
    if (is_store) {
      access_offset = emit_direct_store(a, &emit->cache, op, width, x86::rdx);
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
    stub.op = op;
    stub.guest_pc = pc;
    stub.index = index;
    stub.slot_offset = slot_offset;
    stub.access_offset = access_offset;
    stub.size_sign = size_sign;
    stub.is_store = is_store;
    for (u32 slot = 0; slot < JIT_GPR_CACHE_SLOTS; slot++) {
      stub.cache_guest[slot] = emit->cache.guest[slot];
      stub.cache_dirty[slot] = emit->cache.dirty[slot] ? 1 : 0;
    }

    if (!is_store) {
      asmjit::Label ram_cost = a.new_label();
      a.test(x86::edx, asmjit::imm(0x1F000000u));
      a.jz(ram_cost);
      emit_bios_data_cost(a);
      a.jmp(commit);
      a.bind(ram_cost);
      // RAM data cost is 7 cycles; the fetch is already counted.
      a.add(JIT_CYCLES_REG, asmjit::imm(6));
      a.bind(commit);
      emit_memory_load_commit(a, op, &emit->cache, emit->future_reads[index]);
    }
    return;
  }

  // No-window fallback: keep the software RAM fast path.
  asmjit::Label slow = a.new_label();
  asmjit::Label done = a.new_label();
  asmjit::Label commit;
  if (!is_store) {
    commit = a.new_label();
  }

  cache_read(a, &emit->cache, op->rs, x86::eax);
  a.add(x86::eax, asmjit::imm(op->aux));

  {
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
      if ((BlockOp)op->id == BlockOp::Swc2) {
        emit_gte_read_data(a, op->rt);
        a.mov(x86::ecx, x86::eax);
      } else {
        cache_read(a, &emit->cache, op->rt, x86::ecx);
      }
      if (width == 1) {
        a.mov(x86::byte_ptr(x86::r12, x86::rdx), x86::cl);
      } else if (width == 2) {
        a.mov(x86::word_ptr(x86::r12, x86::rdx), x86::cx);
      } else {
        a.mov(x86::dword_ptr(x86::r12, x86::rdx), x86::ecx);
      }
      a.jmp(done);
    } else {
      if (width == 1) {
        if (sign) {
          a.movsx(x86::eax, x86::byte_ptr(x86::r12, x86::rdx));
        } else {
          a.movzx(x86::eax, x86::byte_ptr(x86::r12, x86::rdx));
        }
      } else if (width == 2) {
        if (sign) {
          a.movsx(x86::eax, x86::word_ptr(x86::r12, x86::rdx));
        } else {
          a.movzx(x86::eax, x86::word_ptr(x86::r12, x86::rdx));
        }
      } else {
        a.mov(x86::eax, x86::dword_ptr(x86::r12, x86::rdx));
      }
      // RAM data cost is 7 cycles; the fetch is already counted.
      a.add(JIT_CYCLES_REG, asmjit::imm(6));
      a.jmp(commit);
    }
  }

  JitRegCache saved = emit->cache;
  a.bind(slow);
  emit_slow_memory(a, op, pc, index, epilogue, emit);
  emit->cache = saved;
  if (!is_store) {
    a.bind(commit);
    emit_memory_load_commit(a, op, &emit->cache, emit->future_reads[index]);
  }
  a.bind(done);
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

static void emit_cached_binary(x86::Assembler& a, JitRegCache* cache,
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

static void emit_cached_immediate(x86::Assembler& a, JitRegCache* cache,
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

static void emit_cached_shift(x86::Assembler& a, JitRegCache* cache,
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

static bool block_op_is_branch(BlockOp id) {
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

static bool block_op_is_memory(BlockOp id) {
  switch (id) {
  case BlockOp::Lb:
  case BlockOp::Lh:
  case BlockOp::Lw:
  case BlockOp::Lbu:
  case BlockOp::Lhu:
  case BlockOp::Sb:
  case BlockOp::Sh:
  case BlockOp::Sw:
  case BlockOp::Lwc2:
  case BlockOp::Swc2:
    return true;
  default:
    return false;
  }
}

static void emit_gte_call(x86::Assembler& a, u32 command, u32 pc) {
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

static void emit_muldiv_call(x86::Assembler& a, u32 kind) {
  a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)), JIT_CYCLES_REG);
  a.push(x86::r8);
  a.push(x86::r9);
  a.push(x86::r10);
  a.push(x86::r11);
#if defined(_WIN32)
  a.mov(x86::r8d, x86::ecx);
  a.mov(x86::edx, x86::eax);
  a.mov(x86::rcx, x86::rbx);
  a.mov(x86::r9d, asmjit::imm(kind));
#else
  a.mov(x86::rdi, x86::rbx);
  a.mov(x86::esi, x86::eax);
  a.mov(x86::edx, x86::ecx);
  a.mov(x86::ecx, asmjit::imm(kind));
#endif
  a.mov(x86::rax, asmjit::imm((uint64_t)(uintptr_t)&cpu_jit_muldiv));
  a.call(x86::rax);
  a.pop(x86::r11);
  a.pop(x86::r10);
  a.pop(x86::r9);
  a.pop(x86::r8);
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
  case BlockOp::Addiu:
  case BlockOp::Slti:
  case BlockOp::Sltiu:
  case BlockOp::Andi:
  case BlockOp::Ori:
  case BlockOp::Xori:
  case BlockOp::Lui:
  case BlockOp::Cop2:
    return true;
  default:
    return false;
  }
}

static void emit_cop2_cold_check(x86::Assembler& a, CachedOp const* op, u32 pc,
                                 u32 index, JitEmitState* emit) {
  DCHECK(emit->cold_count < (u32)countof(emit->cold_exits));
  JitColdExit& cold = emit->cold_exits[emit->cold_count++];
  cold.op = op;
  cold.pc = pc;
  cold.index = index;
  cold.cache = emit->cache;
  cold.label = a.new_label();
  a.mov(x86::edx,
        x86::dword_ptr(x86::rbx, offsetof(Cpu, cop0) + COP0_SR * 4));
  a.test(x86::edx, asmjit::imm(SR_CU2));
  a.jz(cold.label);
}

static void emit_gte_write_data(x86::Assembler& a, u32 reg) {
  constexpr u32 GTE = (u32)offsetof(Cpu, gte);
  auto dword = [](u32 offset) {
    return x86::dword_ptr(x86::rbx, (int32_t)offset);
  };
  auto word = [](u32 offset) {
    return x86::word_ptr(x86::rbx, (int32_t)offset);
  };
  switch (reg) {
  case 0:
  case 2:
  case 4:
    a.mov(dword(GTE + (u32)offsetof(Gte, v) + (reg / 2) * 6), x86::eax);
    break;
  case 1:
  case 3:
  case 5:
    a.mov(word(GTE + (u32)offsetof(Gte, v) + (reg / 2) * 6 + 4), x86::ax);
    break;
  case 6:
    a.mov(dword(GTE + (u32)offsetof(Gte, rgbc)), x86::eax);
    break;
  case 7:
    a.mov(word(GTE + (u32)offsetof(Gte, otz)), x86::ax);
    break;
  case 8:
  case 9:
  case 10:
  case 11:
    a.mov(word(GTE + (u32)offsetof(Gte, ir) + (reg - 8) * 2), x86::ax);
    break;
  case 12:
  case 13:
  case 14:
    a.mov(dword(GTE + (u32)offsetof(Gte, sxy) + (reg - 12) * 4), x86::eax);
    break;
  case 15:
    a.mov(dword(GTE + (u32)offsetof(Gte, sxy) + 12), x86::eax);
    a.mov(x86::ecx, dword(GTE + (u32)offsetof(Gte, sxy) + 4));
    a.mov(x86::edx, dword(GTE + (u32)offsetof(Gte, sxy) + 8));
    a.mov(dword(GTE + (u32)offsetof(Gte, sxy)), x86::ecx);
    a.mov(dword(GTE + (u32)offsetof(Gte, sxy) + 4), x86::edx);
    a.mov(dword(GTE + (u32)offsetof(Gte, sxy) + 8), x86::eax);
    break;
  case 16:
  case 17:
  case 18:
  case 19:
    a.mov(word(GTE + (u32)offsetof(Gte, sz) + (reg - 16) * 2), x86::ax);
    break;
  case 20:
  case 21:
  case 22:
    a.mov(dword(GTE + (u32)offsetof(Gte, rgb) + (reg - 20) * 4), x86::eax);
    break;
  case 23:
    a.mov(dword(GTE + (u32)offsetof(Gte, res1)), x86::eax);
    break;
  case 24:
  case 25:
  case 26:
  case 27:
    a.mov(dword(GTE + (u32)offsetof(Gte, mac) + (reg - 24) * 4), x86::eax);
    if (reg == 24) {
      a.movsxd(x86::rcx, x86::eax);
      a.mov(x86::qword_ptr(x86::rbx,
                           (int32_t)(GTE + (u32)offsetof(Gte, s_mac0))),
            x86::rcx);
    } else if (reg == 27) {
      a.movsxd(x86::rcx, x86::eax);
      a.mov(x86::qword_ptr(x86::rbx,
                           (int32_t)(GTE + (u32)offsetof(Gte, s_mac3))),
            x86::rcx);
    }
    break;
  case 28: {
    a.mov(x86::ecx, x86::eax);
    a.and_(x86::ecx, asmjit::imm(0x7FFFu));
    a.mov(word(GTE + (u32)offsetof(Gte, irgb)), x86::cx);
    a.mov(x86::edx, x86::ecx);
    a.and_(x86::edx, asmjit::imm(0x1Fu));
    a.shl(x86::edx, asmjit::imm(7));
    a.mov(word(GTE + (u32)offsetof(Gte, ir) + 2), x86::dx);
    a.mov(x86::edx, x86::ecx);
    a.shr(x86::edx, asmjit::imm(5));
    a.and_(x86::edx, asmjit::imm(0x1Fu));
    a.shl(x86::edx, asmjit::imm(7));
    a.mov(word(GTE + (u32)offsetof(Gte, ir) + 4), x86::dx);
    a.mov(x86::edx, x86::ecx);
    a.shr(x86::edx, asmjit::imm(10));
    a.and_(x86::edx, asmjit::imm(0x1Fu));
    a.shl(x86::edx, asmjit::imm(7));
    a.mov(word(GTE + (u32)offsetof(Gte, ir) + 6), x86::dx);
    break;
  }
  case 30: {
    a.mov(dword(GTE + (u32)offsetof(Gte, lzcs)), x86::eax);
    a.mov(x86::ecx, x86::eax);
    a.sar(x86::ecx, asmjit::imm(31));
    a.xor_(x86::ecx, x86::eax);
    a.mov(x86::edx, asmjit::imm(32));
    asmjit::Label done = a.new_label();
    a.test(x86::ecx, x86::ecx);
    a.jz(done);
    a.bsr(x86::edx, x86::ecx);
    a.mov(x86::ecx, asmjit::imm(31));
    a.sub(x86::ecx, x86::edx);
    a.mov(x86::edx, x86::ecx);
    a.bind(done);
    a.mov(dword(GTE + (u32)offsetof(Gte, lzcr)), x86::edx);
    break;
  }
  default:
    break;
  }
}

static void emit_gte_write_control(x86::Assembler& a, u32 reg) {
  constexpr u32 GTE = (u32)offsetof(Cpu, gte);
  auto dword = [](u32 offset) {
    return x86::dword_ptr(x86::rbx, (int32_t)offset);
  };
  auto word = [](u32 offset) {
    return x86::word_ptr(x86::rbx, (int32_t)offset);
  };
  switch (reg) {
  case 0:
  case 1:
  case 2:
  case 3:
    a.mov(dword(GTE + (u32)offsetof(Gte, rt) + reg * 4), x86::eax);
    break;
  case 4:
    a.mov(word(GTE + (u32)offsetof(Gte, rt) + 16), x86::ax);
    break;
  case 5:
  case 6:
  case 7:
    a.mov(dword(GTE + (u32)offsetof(Gte, tr) + (reg - 5) * 4), x86::eax);
    break;
  case 8:
  case 9:
  case 10:
  case 11:
    a.mov(dword(GTE + (u32)offsetof(Gte, l) + (reg - 8) * 4), x86::eax);
    break;
  case 12:
    a.mov(word(GTE + (u32)offsetof(Gte, l) + 16), x86::ax);
    break;
  case 13:
  case 14:
  case 15:
    a.mov(dword(GTE + (u32)offsetof(Gte, bk) + (reg - 13) * 4), x86::eax);
    break;
  case 16:
  case 17:
  case 18:
  case 19:
    a.mov(dword(GTE + (u32)offsetof(Gte, lr) + (reg - 16) * 4), x86::eax);
    break;
  case 20:
    a.mov(word(GTE + (u32)offsetof(Gte, lr) + 16), x86::ax);
    break;
  case 21:
  case 22:
  case 23:
    a.mov(dword(GTE + (u32)offsetof(Gte, fc) + (reg - 21) * 4), x86::eax);
    break;
  case 24:
    a.mov(dword(GTE + (u32)offsetof(Gte, ofx)), x86::eax);
    break;
  case 25:
    a.mov(dword(GTE + (u32)offsetof(Gte, ofy)), x86::eax);
    break;
  case 26:
    a.mov(word(GTE + (u32)offsetof(Gte, h)), x86::ax);
    break;
  case 27:
    a.mov(word(GTE + (u32)offsetof(Gte, dqa)), x86::ax);
    break;
  case 28:
    a.mov(dword(GTE + (u32)offsetof(Gte, dqb)), x86::eax);
    break;
  case 29:
    a.mov(word(GTE + (u32)offsetof(Gte, zsf3)), x86::ax);
    break;
  case 30:
    a.mov(word(GTE + (u32)offsetof(Gte, zsf4)), x86::ax);
    break;
  case 31:
    a.and_(x86::eax, asmjit::imm(0x7FFFF000u));
    a.mov(dword(GTE + (u32)offsetof(Gte, flag)), x86::eax);
    break;
  default:
    break;
  }
}

static void emit_gte_read_data(x86::Assembler& a, u32 reg) {
  constexpr u32 GTE = (u32)offsetof(Cpu, gte);
  auto dword = [](u32 offset) {
    return x86::dword_ptr(x86::rbx, (int32_t)offset);
  };
  auto word = [](u32 offset) {
    return x86::word_ptr(x86::rbx, (int32_t)offset);
  };
  switch (reg) {
  case 0:
  case 2:
  case 4:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, v) + (reg / 2) * 6));
    break;
  case 1:
  case 3:
  case 5:
    a.movsx(x86::eax,
            word(GTE + (u32)offsetof(Gte, v) + (reg / 2) * 6 + 4));
    break;
  case 6:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, rgbc)));
    break;
  case 7:
    a.movzx(x86::eax, word(GTE + (u32)offsetof(Gte, otz)));
    break;
  case 8:
  case 9:
  case 10:
  case 11:
    a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, ir) + (reg - 8) * 2));
    break;
  case 12:
  case 13:
  case 14:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, sxy) + (reg - 12) * 4));
    break;
  case 15:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, sxy) + 8));
    break;
  case 16:
  case 17:
  case 18:
  case 19:
    a.movzx(x86::eax, word(GTE + (u32)offsetof(Gte, sz) + (reg - 16) * 2));
    break;
  case 20:
  case 21:
  case 22:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, rgb) + (reg - 20) * 4));
    break;
  case 23:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, res1)));
    break;
  case 24:
  case 25:
  case 26:
  case 27:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, mac) + (reg - 24) * 4));
    break;
  case 28:
  case 29: {
    auto component = [&](u32 offset) {
      a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, ir) + offset));
      a.sar(x86::eax, asmjit::imm(7));
      asmjit::Label non_negative = a.new_label();
      asmjit::Label done = a.new_label();
      a.cmp(x86::eax, asmjit::imm(0));
      a.jge(non_negative);
      a.xor_(x86::eax, x86::eax);
      a.jmp(done);
      a.bind(non_negative);
      a.cmp(x86::eax, asmjit::imm(0x1F));
      a.jle(done);
      a.mov(x86::eax, asmjit::imm(0x1F));
      a.bind(done);
    };
    component(2);
    a.mov(x86::ecx, x86::eax);
    component(4);
    a.shl(x86::eax, asmjit::imm(5));
    a.or_(x86::ecx, x86::eax);
    component(6);
    a.shl(x86::eax, asmjit::imm(10));
    a.or_(x86::ecx, x86::eax);
    a.mov(word(GTE + (u32)offsetof(Gte, irgb)), x86::cx);
    a.movzx(x86::eax, x86::cx);
    break;
  }
  case 30:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, lzcs)));
    break;
  case 31:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, lzcr)));
    break;
  default:
    a.xor_(x86::eax, x86::eax);
    break;
  }
}

static void emit_gte_read_control(x86::Assembler& a, u32 reg) {
  constexpr u32 GTE = (u32)offsetof(Cpu, gte);
  auto dword = [](u32 offset) {
    return x86::dword_ptr(x86::rbx, (int32_t)offset);
  };
  auto word = [](u32 offset) {
    return x86::word_ptr(x86::rbx, (int32_t)offset);
  };
  switch (reg) {
  case 0:
  case 1:
  case 2:
  case 3:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, rt) + reg * 4));
    break;
  case 4:
    a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, rt) + 16));
    break;
  case 5:
  case 6:
  case 7:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, tr) + (reg - 5) * 4));
    break;
  case 8:
  case 9:
  case 10:
  case 11:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, l) + (reg - 8) * 4));
    break;
  case 12:
    a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, l) + 16));
    break;
  case 13:
  case 14:
  case 15:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, bk) + (reg - 13) * 4));
    break;
  case 16:
  case 17:
  case 18:
  case 19:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, lr) + (reg - 16) * 4));
    break;
  case 20:
    a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, lr) + 16));
    break;
  case 21:
  case 22:
  case 23:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, fc) + (reg - 21) * 4));
    break;
  case 24:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, ofx)));
    break;
  case 25:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, ofy)));
    break;
  case 26:
    a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, h)));
    break;
  case 27:
    a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, dqa)));
    break;
  case 28:
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, dqb)));
    break;
  case 29:
    a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, zsf3)));
    break;
  case 30:
    a.movsx(x86::eax, word(GTE + (u32)offsetof(Gte, zsf4)));
    break;
  case 31: {
    a.mov(x86::eax, dword(GTE + (u32)offsetof(Gte, flag)));
    a.mov(x86::ecx, x86::eax);
    a.and_(x86::eax, asmjit::imm(0x7FFFF000u));
    a.and_(x86::ecx, asmjit::imm(0x7F87E000u));
    asmjit::Label done = a.new_label();
    a.test(x86::ecx, x86::ecx);
    a.jz(done);
    a.or_(x86::eax, asmjit::imm(0x80000000u));
    a.bind(done);
    break;
  }
  default:
    a.xor_(x86::eax, x86::eax);
    break;
  }
}

void emit_inline(x86::Assembler& a, Bus const* bus, CachedOp const* op, u32 pc,
                 asmjit::Label epilogue, JitEmitState* emit, bool patch,
                 bool slow_pc, u32 index) {
  emit_common(a, op, pc);

  if (!block_op_uses_gpr_cache((BlockOp)op->id) &&
      !block_op_is_memory((BlockOp)op->id) &&
      !block_op_is_branch((BlockOp)op->id)) {
    cache_flush(a, &emit->cache);
  }

  // A conditional branch keeps its fall-through in `next_pc` when not taken.
  // The per-op advance is gone, so restore that value before the branch. A
  // branch in a delay slot inherits the outer target instead.
  if (op_is_control((BlockOp)op->id) &&
      (op->flags & BLOCK_OP_DELAY_SLOT) == 0) {
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(pc + 8));
  }

  switch ((BlockOp)op->id) {
  case BlockOp::Nop:
    break;
  case BlockOp::Sll:
  case BlockOp::Srl:
  case BlockOp::Sra:
    emit_cached_shift(a, &emit->cache, op, emit->future_reads[index], false);
    break;
  case BlockOp::Sllv:
  case BlockOp::Srlv:
  case BlockOp::Srav:
    emit_cached_shift(a, &emit->cache, op, emit->future_reads[index], true);
    break;
  case BlockOp::Addu:
    emit_cached_binary(a, &emit->cache, op, emit->future_reads[index],
                       CachedAlu::Add);
    break;
  case BlockOp::Subu:
    emit_cached_binary(a, &emit->cache, op, emit->future_reads[index],
                       CachedAlu::Sub);
    break;
  case BlockOp::Addiu:
    emit_cached_immediate(a, &emit->cache, op, emit->future_reads[index],
                          CachedAlu::Add);
    break;
  case BlockOp::And:
    emit_cached_binary(a, &emit->cache, op, emit->future_reads[index],
                       CachedAlu::And);
    break;
  case BlockOp::Or:
    emit_cached_binary(a, &emit->cache, op, emit->future_reads[index],
                       CachedAlu::Or);
    break;
  case BlockOp::Xor:
    emit_cached_binary(a, &emit->cache, op, emit->future_reads[index],
                       CachedAlu::Xor);
    break;
  case BlockOp::Nor:
    emit_cached_binary(a, &emit->cache, op, emit->future_reads[index],
                       CachedAlu::Nor);
    break;
  case BlockOp::Slt:
    emit_cached_binary(a, &emit->cache, op, emit->future_reads[index],
                       CachedAlu::Slt);
    break;
  case BlockOp::Sltu:
    emit_cached_binary(a, &emit->cache, op, emit->future_reads[index],
                       CachedAlu::Sltu);
    break;
  case BlockOp::Slti:
    emit_cached_immediate(a, &emit->cache, op, emit->future_reads[index],
                          CachedAlu::Slt);
    break;
  case BlockOp::Sltiu:
    emit_cached_immediate(a, &emit->cache, op, emit->future_reads[index],
                          CachedAlu::Sltu);
    break;
  case BlockOp::Andi:
    emit_cached_immediate(a, &emit->cache, op, emit->future_reads[index],
                          CachedAlu::And);
    break;
  case BlockOp::Ori:
    emit_cached_immediate(a, &emit->cache, op, emit->future_reads[index],
                          CachedAlu::Or);
    break;
  case BlockOp::Xori:
    emit_cached_immediate(a, &emit->cache, op, emit->future_reads[index],
                          CachedAlu::Xor);
    break;
  case BlockOp::Lui: {
    bool keep = (emit->future_reads[index] & (1u << op->rt)) != 0;
    a.mov(x86::eax, asmjit::imm(op->aux << 16));
    cache_write(a, &emit->cache, op->rt, x86::eax, keep);
    break;
  }
  case BlockOp::Cop2: {
    emit_cop2_cold_check(a, op, pc, index, emit);
    u32 rs = (u32)op->rs;
    u32 rd = (u32)op->rd;
    if (rs >= 16) {
      cache_flush(a, &emit->cache);
#if defined(_WIN32)
      a.lea(x86::rcx,
            x86::qword_ptr(x86::rbx, (int32_t)offsetof(Cpu, gte)));
      a.mov(x86::edx, asmjit::imm(op->aux));
#else
      a.lea(x86::rdi,
            x86::qword_ptr(x86::rbx, (int32_t)offsetof(Cpu, gte)));
      a.mov(x86::esi, asmjit::imm(op->aux));
#endif
      a.mov(x86::rax, asmjit::imm((u64)(uintptr_t)&gte_execute));
      a.call(x86::rax);
      u32 cycles = gte_command_cycles(op->aux);
      if (cycles != 0) {
        a.add(JIT_CYCLES_REG, asmjit::imm((u64)cycles));
      }
      break;
    }
    switch (rs) {
    case 0:
      emit_gte_read_data(a, rd);
      emit_load_commit(a, op, &emit->cache, emit->future_reads[index]);
      break;
    case 2:
      emit_gte_read_control(a, rd);
      emit_load_commit(a, op, &emit->cache, emit->future_reads[index]);
      break;
    case 4:
      cache_read(a, &emit->cache, op->rt, x86::eax);
      emit_gte_write_data(a, rd);
      break;
    case 6:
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
    cache_read(a, &emit->cache, op->rs, x86::eax);
    cache_read(a, &emit->cache, op->rt, x86::ecx);
    u32 kind = (BlockOp)op->id == BlockOp::Mult    ? 0u
               : (BlockOp)op->id == BlockOp::Multu ? 1u
               : (BlockOp)op->id == BlockOp::Div   ? 2u
                                                   : 3u;
    emit_muldiv_call(a, kind);
    break;
  }
  case BlockOp::Mfhi:
  case BlockOp::Mflo: {
    u32 offset = (BlockOp)op->id == BlockOp::Mfhi ? offsetof(Cpu, hi)
                                                  : offsetof(Cpu, lo);
    asmjit::Label ready = a.new_label();
    a.mov(x86::eax, x86::dword_ptr(x86::rbx, offset));
    a.mov(x86::rdx, x86::qword_ptr(x86::rbx, offsetof(Cpu, muldiv_ready)));
    // The interpreter checks readiness before it adds the mfhi/mflo fetch
    // cost. emit_common already added it, so take it back across the wait.
    if (op->fetch_cycles != 0) {
      a.sub(JIT_CYCLES_REG, asmjit::imm((u64)op->fetch_cycles));
    }
    a.cmp(x86::rdx, JIT_CYCLES_REG);
    a.jbe(ready);
    a.sub(x86::rdx, JIT_CYCLES_REG);
    a.add(JIT_CYCLES_REG, x86::rdx);
    a.bind(ready);
    if (op->fetch_cycles != 0) {
      a.add(JIT_CYCLES_REG, asmjit::imm((u64)op->fetch_cycles));
    }
    bool keep = (emit->future_reads[index] & (1u << op->rd)) != 0;
    cache_write(a, &emit->cache, op->rd, x86::eax, keep);
    break;
  }
  case BlockOp::Mthi:
  case BlockOp::Mtlo: {
    u32 offset = (BlockOp)op->id == BlockOp::Mthi ? offsetof(Cpu, hi)
                                                  : offsetof(Cpu, lo);
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.mov(x86::dword_ptr(x86::rbx, offset), x86::eax);
    a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, muldiv_ready)),
          asmjit::imm(0));
    break;
  }
  case BlockOp::J:
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(op->aux));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), asmjit::imm(1));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Jal:
    a.mov(x86::ecx, asmjit::imm(pc + 8));
    cache_write(a, &emit->cache, 31, x86::ecx, false);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(op->aux));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), asmjit::imm(1));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Beq:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    cache_read(a, &emit->cache, op->rt, x86::ecx);
    a.cmp(x86::eax, x86::ecx);
    a.mov(x86::ecx, asmjit::imm(op->aux));
    a.mov(x86::edx, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
    a.cmovne(x86::ecx, x86::edx);
    a.sete(x86::al);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::ecx);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), x86::al);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Bne:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    cache_read(a, &emit->cache, op->rt, x86::ecx);
    a.cmp(x86::eax, x86::ecx);
    a.mov(x86::ecx, asmjit::imm(op->aux));
    a.mov(x86::edx, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
    a.cmovz(x86::ecx, x86::edx);
    a.setne(x86::al);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::ecx);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), x86::al);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Blez:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.cmp(x86::eax, asmjit::imm(0));
    a.mov(x86::ecx, asmjit::imm(op->aux));
    a.mov(x86::edx, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
    a.cmovg(x86::ecx, x86::edx);
    a.setle(x86::al);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::ecx);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), x86::al);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Bgtz:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.cmp(x86::eax, asmjit::imm(0));
    a.mov(x86::ecx, asmjit::imm(op->aux));
    a.mov(x86::edx, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
    a.cmovle(x86::ecx, x86::edx);
    a.setg(x86::al);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::ecx);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), x86::al);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Regimm:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.test(x86::eax, x86::eax);
    a.sets(x86::al);
    if ((op->rt & 1u) != 0) {
      a.xor_(x86::al, asmjit::imm(1));
    }
    a.movzx(x86::eax, x86::al);
    a.mov(x86::ecx, asmjit::imm(op->aux));
    a.mov(x86::edx, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
    a.test(x86::eax, x86::eax);
    a.cmovz(x86::ecx, x86::edx);
    if (op->writes_reg == 31) {
      a.mov(x86::edx, asmjit::imm(pc + 8));
      cache_write(a, &emit->cache, 31, x86::edx, false);
    }
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::ecx);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), x86::al);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Jr:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::eax);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), asmjit::imm(1));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Jalr:
    cache_read(a, &emit->cache, op->rs, x86::eax);
    a.mov(x86::ecx, asmjit::imm(pc + 8));
    cache_write(a, &emit->cache, op->rd, x86::ecx, false);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::eax);
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)), asmjit::imm(1));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  case BlockOp::Bc2: {
    bool take = (op->rt & 1u) == 0;
    if (take) {
      a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
            asmjit::imm(op->aux));
    }
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, branch_taken)),
          asmjit::imm(take ? 1 : 0));
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(1));
    break;
  }
  case BlockOp::Lb:
  case BlockOp::Lh:
  case BlockOp::Lw:
  case BlockOp::Lbu:
  case BlockOp::Lhu:
  case BlockOp::Sb:
  case BlockOp::Sh:
  case BlockOp::Sw:
  case BlockOp::Lwc2:
  case BlockOp::Swc2:
    emit_memory(a, bus, op, pc, epilogue, emit, patch, slow_pc, index);
    break;
  default:
    NOTREACHED();
    break;
  }
}

void emit_helper_call(x86::Assembler& a, u32 index, JitRegCache* cache) {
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

// Resolves the next compiled block for the tail jump. The generated code has
// already checked the device boundary, deadline, and pending interrupt; this
// path handles the watch list, fetch eligibility, cache lookup, and the hot
// threshold fallback.
static void* chain_fail(CachedBlock* current) {
  if (current != nullptr) {
    current->jit_next_pc = 0;
    current->jit_next_block = nullptr;
  }
  return nullptr;
}

static void* cpu_jit_chain(Cpu* cpu, Bus* bus, CodeCache* cache,
                           CachedBlock* current) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(cache);
  if (cache->jit == nullptr) {
    return chain_fail(current);
  }
  if (current != nullptr &&
      (current->flags & BLOCK_FLAG_WRITES_SR) != 0) {
    return chain_fail(current);
  }
  if (cpu->exception_taken || bus->immediate || cpu->irq_pending != 0) {
    return chain_fail(current);
  }
  if (cpu->in_delay_slot || cpu->next_pc != cpu->pc + 4) {
    return chain_fail(current);
  }
  if (!bus_fetch_is_cacheable(bus, cpu->pc)) {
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
    current->jit_next_pc = cpu->pc;
    current->jit_next_block = block;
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

static void emit_shared_root(x86::Assembler& a) {
  a.push(x86::rbx);
  a.push(x86::rbp);
  a.push(x86::r12);
  a.push(x86::r13);
  a.push(x86::r15);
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

static void emit_shared_return(x86::Assembler& a) {
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, in_delay_slot)), asmjit::imm(0));
  a.mov(x86::rax, JIT_CYCLES_REG);
  a.mov(x86::qword_ptr(x86::rbx, offsetof(Cpu, cycles_total)), JIT_CYCLES_REG);
  a.sub(x86::rax, x86::qword_ptr(x86::rsp, JIT_START_CYCLES_OFFSET));
  a.add(x86::rsp, JIT_FRAME_SIZE);
#if defined(_WIN32)
  a.pop(x86::rdi);
#endif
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

static void emit_chain_dispatch(x86::Assembler& a,
                                asmjit::Label return_label) {
  asmjit::Label slow = a.new_label();
  a.cmp(JIT_CYCLES_REG, x86::r13);
  a.jae(return_label);
  a.cmp(x86::dword_ptr(x86::rbx, offsetof(Cpu, irq_pending)), asmjit::imm(0));
  a.jne(return_label);
#if defined(_WIN32)
  a.test(x86::r15, x86::r15);
  a.jz(return_label);
  a.cmp(x86::byte_ptr(x86::r15, offsetof(CodeCache, no_chain)),
        asmjit::imm(0));
  a.jne(return_label);
#else
  a.mov(x86::r10, x86::qword_ptr(x86::rsp, JIT_CACHE_STACK_OFFSET));
  a.test(x86::r10, x86::r10);
  a.jz(return_label);
  a.cmp(x86::byte_ptr(x86::r10, offsetof(CodeCache, no_chain)),
        asmjit::imm(0));
  a.jne(return_label);
#endif
  a.mov(x86::eax, x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)));
  a.cmp(x86::dword_ptr(x86::r14, offsetof(CachedBlock, jit_next_pc)),
        x86::eax);
  a.jne(slow);
  a.mov(x86::rcx,
        x86::qword_ptr(x86::r14, offsetof(CachedBlock, jit_next_block)));
  a.test(x86::rcx, x86::rcx);
  a.jz(slow);
  a.cmp(x86::dword_ptr(x86::rcx, offsetof(CachedBlock, pc)), x86::eax);
  a.jne(slow);
  // Direct accesses bake mirror/BIOS immediates from compile time.
  a.mov(x86::eax, x86::dword_ptr(x86::rbp, offsetof(Bus, map_generation)));
  a.cmp(x86::dword_ptr(x86::rcx, offsetof(CachedBlock, map_generation)),
        x86::eax);
  a.jne(slow);
  a.mov(x86::rax,
        x86::qword_ptr(x86::rcx, offsetof(CachedBlock, jit_chain_entry)));
  a.test(x86::rax, x86::rax);
  a.jz(slow);
  a.jmp(x86::rax);

  a.bind(slow);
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
}

static JitSharedStubs const* jit_shared_stubs() {
  static JitSharedStubs storage{};
  static JitSharedStubs const* stubs = [&]() -> JitSharedStubs const* {
    asmjit::JitRuntime& runtime = jit_runtime();
    asmjit::CodeHolder code;
    asmjit::Error err =
        code.init(runtime.environment(), runtime.cpu_features());
    if (err != asmjit::Error::kOk) {
      LOG_WARNING(Jit, "shared stubs init failed: {}", (u32)err);
      return nullptr;
    }
    x86::Assembler a(&code);
    asmjit::Label return_label = a.new_label();
    emit_shared_root(a);
    u32 const return_offset = (u32)a.offset();
    a.bind(return_label);
    emit_shared_return(a);
    u32 const chain_offset = (u32)a.offset();
    emit_chain_dispatch(a, return_label);
    err = a.finalize();
    if (err != asmjit::Error::kOk) {
      LOG_WARNING(Jit, "shared stubs finalize failed: {}", (u32)err);
      return nullptr;
    }
    err = code.flatten();
    if (err != asmjit::Error::kOk) {
      LOG_WARNING(Jit, "shared stubs flatten failed: {}", (u32)err);
      return nullptr;
    }
    asmjit::JitAllocator::Span span;
    err = runtime.allocator().alloc(
        asmjit::Out<asmjit::JitAllocator::Span>(span), code.code_size());
    if (err != asmjit::Error::kOk) {
      LOG_WARNING(Jit, "shared stubs alloc failed: {}", (u32)err);
      return nullptr;
    }
    err = code.relocate_to_base((uint64_t)(uintptr_t)span.rx());
    if (err != asmjit::Error::kOk) {
      runtime.allocator().release(span.rx());
      LOG_WARNING(Jit, "shared stubs relocate failed: {}", (u32)err);
      return nullptr;
    }
    err = runtime.allocator().write(span, [&](asmjit::JitAllocator::Span& out) {
      if (out.rw() == nullptr) {
        return asmjit::Error::kInvalidState;
      }
      return code.copy_flattened_data(out.rw(), code.code_size());
    });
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

void emit_block(x86::Assembler& a, Bus const* bus, CachedBlock const* block,
                JitEmitState* emit, bool patch, JitContext const* jit) {
  emit->count = 0;
  emit->cold_count = 0;
  emit->side_exit_count = 0;
  emit->chain_offset = 0;
  emit->return_offset = 0;
  u32 future = 0;
  for (u32 i = block->count; i-- > 0;) {
    emit->future_reads[i] = future;
    for (u32 reg = 1; reg < 32; reg++) {
      if (op_reads_reg(&block->ops[i], reg)) {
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
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, exception_taken)),
        asmjit::imm(0));

  for (u32 i = 0; i < block->count; i++) {
    CachedOp const* op = &block->ops[i];
    u32 pc = block->pc + 4 * i;
    bool slow_pc = slow_pc_contains(jit, pc);

    bool prev_delayed_load = false;
    if (i > 0) {
      CachedOp const* prev = &block->ops[i - 1];
      prev_delayed_load = (prev->flags & BLOCK_OP_LOADS) != 0 &&
                          prev->load_mode == BLOCK_LOAD_DELAYED;
    }
    bool inlinable = can_inline((BlockOp)op->id) && !prev_delayed_load;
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
      if (i > 0 && !op_is_control((BlockOp)block->ops[i - 1].id)) {
        a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
              asmjit::imm(pc + 4));
      }
      if ((BlockOp)op->id == BlockOp::Cop2 && op->rs >= 16) {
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
      side.target = block->ops[i - 1].aux;
      side.current_pc = pc;
      side.cache = emit->cache;
    }
  }

  // Every normal block end spills the cached guest values before the
  // architectural pc/count state is published.
  cache_flush(a, &emit->cache);

  // Restore the architectural pc state once per block. The interpreter's
  // `pc` is the address after the last executed op; a branch and its delay
  // slot leave the branch target in `next_pc`, and a helper delay slot has
  // already folded it.
  a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, in_delay_slot)), asmjit::imm(0));
  a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, current_pc)),
        asmjit::imm(block->pc + 4 * (u32)(block->count - 1)));
  bool const has_control = block->slot_index != BLOCK_NO_SLOT;
  bool const last_is_slot = (u32)block->slot_index + 1u == (u32)block->count;
  bool const last_inlined = emit->inlined[block->count - 1];
  if (has_control && last_is_slot && !last_inlined) {
    // The helper advanced pc/next_pc itself.
  } else if (has_control) {
    a.mov(x86::eax, x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)));
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)), x86::eax);
    a.add(x86::eax, 4);
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)), x86::eax);
  } else {
    u32 next = block->pc + 4u * (u32)block->count;
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, pc)), asmjit::imm(next));
    a.mov(x86::dword_ptr(x86::rbx, offsetof(Cpu, next_pc)),
          asmjit::imm(next + 4));
  }
  if (!op_is_control((BlockOp)block->ops[block->count - 1].id)) {
    a.mov(x86::byte_ptr(x86::rbx, offsetof(Cpu, delay_next)), asmjit::imm(0));
  }

  // Normal block end. Exception, device-store, delay-slot, and non-linear
  // exits already jump to the return path at their op; the block-end
  // normalization above establishes the architectural pc state. A block that
  // can change COP0 SR (including SR.IsC) must return to the runner so the
  // next execution mode is selected there; only the run deadline and chain
  // controls remain for other blocks.
  void* tail = (block->flags & BLOCK_FLAG_WRITES_SR) != 0
                   ? shared->return_entry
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

  // Out-of-line slow stubs. A fault handler patches the matching slot to
  // jump here; the stub completes the access through the shared helper and
  // returns to the scheduler.
  for (u32 i = 0; i < emit->count; i++) {
    JitStub& stub = emit->stubs[i];
    a.bind(stub.label);
    stub.stub_offset = (u32)a.offset();
    JitRegCache saved = emit->cache;
    cache_clear(&emit->cache);
    for (u32 slot = 0; slot < JIT_GPR_CACHE_SLOTS; slot++) {
      emit->cache.guest[slot] = stub.cache_guest[slot];
      emit->cache.dirty[slot] = stub.cache_dirty[slot] != 0;
    }
    emit_slow_memory(a, stub.op, stub.guest_pc, stub.index, return_block, emit);
    emit->cache = saved;
  }

  // Cold exits for CU2-disabled COP2 operations. The hot path checks CU2 and
  // branches here; the shared helper raises the exception and ends the block.
  for (u32 i = 0; i < emit->cold_count; i++) {
    JitColdExit& cold = emit->cold_exits[i];
    a.bind(cold.label);
    emit->cache = cold.cache;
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
static u8* patch_callsite(JitContext* jit, JitSpan* span, JitCallsite* site) {
  u8* slot = span->rw + site->slot_offset;
  if (slot == nullptr) {
    return nullptr;
  }
  if (slot[0] == 0xE9) {
    return span->rx + site->slot_offset;
  }
  u8* stub = span->rx + site->stub_offset;
  int32_t rel = (int32_t)(stub - (span->rx + site->slot_offset + 5));
  slot[0] = 0xE9;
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
  state.in_handler = true;
  u8* resume = patch_callsite(state.jit, span, site);
  if (resume != nullptr) {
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
    ((JitContext*)ctx)->slow_pc_count = 0;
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
  JitScratch& scratch = jit_scratch();
  asmjit::CodeHolder& code = scratch.code;
  x86::Assembler& a = scratch.assembler;

  asmjit::Error err;
  if (scratch.initialized) {
    err = code.reinit();
    if (err != asmjit::Error::kOk) {
      LOG_WARNING(Jit, "code.reinit failed: {}", (u32)err);
      code.reset();
      scratch.initialized = false;
      return nullptr;
    }
  } else {
    err = code.init(runtime.environment(), runtime.cpu_features());
    if (err != asmjit::Error::kOk) {
      LOG_WARNING(Jit, "code.init failed: {}", (u32)err);
      return nullptr;
    }
    err = code.attach(&a);
    if (err != asmjit::Error::kOk) {
      LOG_WARNING(Jit, "code.attach failed: {}", (u32)err);
      code.reset();
      return nullptr;
    }
    scratch.initialized = true;
  }

  JitEmitState emit{};
  emit_block(a, bus, block, &emit, jit->fault_handler, jit);
  err = a.finalize();
  if (err != asmjit::Error::kOk) {
    LOG_WARNING(Jit, "assembler failed: {}", (u32)err);
    return nullptr;
  }
  err = code.flatten();
  if (err != asmjit::Error::kOk) {
    LOG_WARNING(Jit, "code.flatten failed: {}", (u32)err);
    return nullptr;
  }

  asmjit::JitAllocator::Span span;
  err = runtime.allocator().alloc(asmjit::Out<asmjit::JitAllocator::Span>(span),
                                  code.code_size());
  if (err != asmjit::Error::kOk) {
    LOG_WARNING(Jit, "span alloc failed: {}", (u32)err);
    return nullptr;
  }

  err = code.relocate_to_base((uint64_t)(uintptr_t)span.rx());
  if (err != asmjit::Error::kOk) {
    runtime.allocator().release(span.rx());
    LOG_WARNING(Jit, "relocate failed: {}", (u32)err);
    return nullptr;
  }

  err = runtime.allocator().write(span, [&](asmjit::JitAllocator::Span& out) {
    if (out.rw() == nullptr) {
      return asmjit::Error::kInvalidState;
    }
    return code.copy_flattened_data(out.rw(), code.code_size());
  });
  if (err != asmjit::Error::kOk) {
    runtime.allocator().release(span.rx());
    LOG_WARNING(Jit, "span write failed: {}", (u32)err);
    return nullptr;
  }

  if (jit->span_count >= JIT_MAX_SPANS ||
      jit->site_count + emit.count > JIT_MAX_SITES || emit.count > 0x1FFFu ||
      code.code_size() > 0xFFFFFFFFu) {
    runtime.allocator().release(span.rx());
    return nullptr;
  }

  // Publish the chain entry only after every allocation and capacity check
  // succeeds. A rejected block keeps a null chain entry so the generated
  // code cannot jump into a released span. Low-RAM blocks are never chain
  // targets: the C resolver must revalidate their words through the cache
  // lookup before entering the root entry.
  block->jit_chain_entry =
      (block->flags & BLOCK_FLAG_LOW_RAM) != 0
          ? nullptr
          : (u8*)span.rx() + emit.chain_offset;
  block->jit_body_entry = (u8*)span.rx() + emit.chain_offset;

  u32 const site_start = jit->site_count;
  for (u32 i = 0; i < emit.count; i++) {
    JitStub const& stub = emit.stubs[i];
    JitCallsite& site = jit->sites[jit->site_count++];
    mem_zero(&site, (iz)sizeof(JitCallsite));
    site.access_offset = stub.access_offset;
    site.slot_offset = stub.slot_offset;
    site.stub_offset = stub.stub_offset;
    site.guest_pc = stub.guest_pc;
    site.width = (u16)(stub.size_sign & 7u);
    site.sign = (stub.size_sign & 8u) != 0;
    site.is_write = stub.is_store;
    site.dst = (u8)stub.op->rt;
    site.load_mode = (u8)stub.op->load_mode;
  }

  JitSpan& info = jit->spans[jit->span_count++];
  info.rx = (u8*)span.rx();
  info.rw = (u8*)span.rw();
  info.size = (u32)code.code_size();
  info.site_start = site_start;
  info.site_count = emit.count;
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
    mem_copy(&jit->spans[out_span++], &span, (iz)sizeof(JitSpan));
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
  ctx->span_count = 0;
  ctx->compile_count = 0;
  ctx->patch_count = 0;
  ctx->site_count = 0;
  ctx->slow_pc_count = 0;
  ctx->retired_count = 0;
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
