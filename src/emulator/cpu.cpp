#include "cpu.h"

#include "block_cache.h"

static inline u32 get_gpr(Cpu* cpu, u32 index) { return cpu->gpr[index]; }

// Cached interrupt predicate: nonzero when SR.IEC is set and a masked pending
// CAUSE bit is set. Keeping the result in the CPU turns an idle block-entry
// check into one load and a branch.
static inline u32 irq_pending_from_cpu(Cpu const* cpu) {
  u32 sr = cpu->cop0[COP0_SR];
  if ((sr & SR_IEC) == 0) {
    return 0;
  }
  u32 mask = sr & (CAUSE_IP0 | CAUSE_IP1 | CAUSE_IP2);
  return cpu->cop0[COP0_CAUSE] & mask;
}

static inline void refresh_irq_pending(Cpu* cpu) {
  cpu->irq_pending = irq_pending_from_cpu(cpu);
}

void cpu_refresh_irq_pending(Cpu* cpu) {
  DCHECK(cpu);
  refresh_irq_pending(cpu);
}

bool cpu_watch_hash_build(u32 const* pc, iz count, u32* slots) {
  DCHECK(slots);
  if (count > (iz)(CPU_WATCH_HASH_SLOTS / 2)) {
    return false;
  }
  mem_zero(slots, (iz)(CPU_WATCH_HASH_SLOTS * sizeof(u32)));
  for (iz i = 0; i < count; i++) {
    u32 entry = pc[i] | 1u;
    u32 slot = (pc[i] * 0x9E3779B1u) >> 26;
    while (slots[slot] != 0) {
      slot = (slot + 1u) & (CPU_WATCH_HASH_SLOTS - 1u);
    }
    slots[slot] = entry;
  }
  return true;
}

static inline bool watch_hit(CpuWatch const& watch, u32 pc) {
  if (watch.hash != nullptr) {
    u32 slot = (pc * 0x9E3779B1u) >> 26;
    for (;;) {
      u32 entry = watch.hash[slot];
      if (entry == 0) {
        return false;
      }
      if (entry == (pc | 1u)) {
        return true;
      }
      slot = (slot + 1u) & (CPU_WATCH_HASH_SLOTS - 1u);
    }
  }
  for (iz i = 0; i < watch.count; i++) {
    if (watch.pc[i] == pc) {
      return true;
    }
  }
  return false;
}

static inline void set_gpr(Cpu* cpu, u32 index, u32 value) {
  if (index != 0) {
    cpu->gpr[index] = value;
    cpu->written_mask |= 1u << index;
  }
}

static void take_exception(Cpu* cpu, u32 code, u32 badvaddr, u32 ce = 0) {
  bool delay = cpu->in_delay_slot;
  u32 epc = delay ? cpu->current_pc - 4 : cpu->current_pc;

  // A load that was still in its delay slot when the exception arrived
  // completes while the handler runs, so both the saved context and the
  // re-executed delay slot observe the loaded value.
  // ps1_docs/cpu/cpuspecifications.md (Caution - Load Delay)
  if (cpu->pending_load.valid) {
    set_gpr(cpu, cpu->pending_load.reg, cpu->pending_load.value);
    cpu->pending_load.valid = false;
  }

  u32 cause = cpu->cop0[COP0_CAUSE];
  cause = (cause & ~0x7Cu) | (code << 2);
  // CE holds the coprocessor number for a Coprocessor Unusable exception.
  cause = (cause & ~0x30000000u) | ((ce & 3u) << 28);
  if (delay) {
    cause |= CAUSE_BD;
    cause = (cause & ~CAUSE_BT) | (cpu->branch_taken ? CAUSE_BT : 0u);
  } else {
    cause &= ~(CAUSE_BD | CAUSE_BT);
  }
  cpu->cop0[COP0_CAUSE] = cause;
  cpu->cop0[COP0_EPC] = epc;

  if (code == EXC_ADEL || code == EXC_ADES) {
    cpu->cop0[COP0_BADVADDR] = badvaddr;
  }

  // current -> previous, previous -> old, old cleared, matching rfe's inverse.
  // ps1_docs/cpu/cpuspecifications.md (SR bit table)
  u32 sr = cpu->cop0[COP0_SR];
  cpu->cop0[COP0_SR] = (sr & ~0x3Fu) | ((sr & 0x0Fu) << 2);
  refresh_irq_pending(cpu);

  cpu->pc = CPU_EXCEPTION_VECTOR;
  cpu->next_pc = CPU_EXCEPTION_VECTOR + 4;
  cpu->in_delay_slot = false;
  cpu->delay_next = false;
  cpu->pending_load.valid = false;
  cpu->exception_taken = true;
}

static void execute(Cpu* cpu, Bus* bus, u32 inst);

// ps1_docs/cpu/cpuspecifications.md, "Interrupts vs GTE Commands": an
// interrupt taken on a COP2 command executes the command anyway, and EPC
// still points at it so the BIOS handler can advance past it.
static bool is_gte_command(u32 inst) {
  return (inst >> 26) == 0x12u && ((inst >> 21) & 0x1Fu) >= 0x10u;
}

static void check_interrupt(Cpu* cpu, Bus* bus) {
  // The software interrupt lines (IP0/IP1) are driven by CAUSE bits 8-9 and
  // masked by SR bits 8-9; the interrupt controller drives IP2 through SR bit
  // 10. ps1_docs/cpu/cpuspecifications.md, cop0r13 and SR bit table.
  u32 const sr = cpu->cop0[COP0_SR];
  if ((sr & SR_IEC) == 0 ||
      (cpu->cop0[COP0_CAUSE] & sr & (CAUSE_IP0 | CAUSE_IP1 | CAUSE_IP2)) == 0) {
    return;
  }
  {
    // A command in a branch delay slot is excluded: the documented BIOS
    // workaround does not cover that case.
    if (!cpu->in_delay_slot && (sr & SR_CU2) != 0) {
      u32 inst = bus_fetch32(bus, cpu->current_pc);
      if (!bus->fault && is_gte_command(inst)) {
        execute(cpu, bus, inst);
      }
    }
    take_exception(cpu, EXC_INT, 0);
  }
}

static void branch_set(Cpu* cpu, u32 target, bool take) {
  cpu->delay_next = true;
  cpu->branch_taken = take;
  if (take) {
    cpu->next_pc = target;
  }
}

static u32 branch_target(Cpu* cpu, InstFields f) {
  return cpu->current_pc + 4 + (imm_se(f) << 2);
}

// Isolated-mode i-cache access. ps1_docs/system/memorycontrol.md, "FFFE0130h -
// BCC": with SR.IsC set, address bits 11-2 select a code word and bits 11-4 a
// tag line, and BCC IS1 gates the access while TAG selects tag memory. The
// masks also keep scratchpad, I/O, and unmapped addresses on the same path;
// none of them is read or raises a bus error. Refill and line-valid timing are
// not modeled.
enum : u32 {
  ICACHE_CODE_WORDS = 1024,
  ICACHE_TAG_LINES = 256,
  BCC_TAG = 1u << 2,
  BCC_IS1 = 1u << 11,
};

static u32 icache_code_index(u32 addr) {
  return (addr >> 2) & (ICACHE_CODE_WORDS - 1u);
}

static u32 icache_tag_index(u32 addr) {
  return (addr >> 4) & (ICACHE_TAG_LINES - 1u);
}

static u32 icache_read(Cpu const* cpu, Bus const* bus, u32 addr) {
  u32 bcc = bus->cache_control;
  if ((bcc & BCC_IS1) == 0) {
    // IS1 clear addresses nothing, but a load still returns what an earlier
    // 0001E988h isolated store left in code-word storage.
    return cpu->icache_code[icache_code_index(addr)];
  }
  if ((bcc & BCC_TAG) != 0) {
    u32 tag = cpu->icache_tag[icache_tag_index(addr)];
    u32 valid = tag & 0xFu;
    u32 match = (tag & 0xFFFFF000u) == (addr & 0xFFFFF000u) ? 0x10u : 0u;
    return valid | match;
  }
  return cpu->icache_code[icache_code_index(addr)];
}

static void icache_write(Cpu* cpu, Bus const* bus, u32 addr, u32 value) {
  u32 bcc = bus->cache_control;
  if ((bcc & BCC_IS1) == 0) {
    return;
  }
  if ((bcc & BCC_TAG) != 0) {
    cpu->icache_tag[icache_tag_index(addr)] =
        (value & 0xFu) | (addr & 0xFFFFF000u);
    return;
  }
  // Halfword and byte stores write the whole register to the code word.
  cpu->icache_code[icache_code_index(addr)] = value;
}

// Width and sign are compile-time classes on the interpreter hot path. The
// cold dispatchers below keep the runtime callers (the JIT helper entries) on
// the same fixed instantiation set. ps1_docs/cpu/cpuspecifications.md
template <u32 Width, bool Sign>
static bool load_bus(Cpu* cpu, Bus* bus, u32 addr, u32* out) {
  static_assert(Width == 1 || Width == 2 || Width == 4);
  if constexpr (Width > 1) {
    if ((addr & (Width - 1u)) != 0) {
      take_exception(cpu, EXC_ADEL, addr);
      return false;
    }
  }

  if ((cpu->cop0[COP0_SR] & SR_ISC) != 0) {
    bus->fault = false;
    u32 word = icache_read(cpu, bus, addr);
    if constexpr (Width == 1) {
      word = (word >> ((addr & 3u) * 8u)) & 0xFFu;
    } else if constexpr (Width == 2) {
      word = (word >> ((addr & 2u) * 8u)) & 0xFFFFu;
    }
    if constexpr (Sign && Width == 1) {
      word = (u32)(s32)(s8)word;
    } else if constexpr (Sign && Width == 2) {
      word = (u32)(s32)(s16)word;
    }
    *out = word;
    return true;
  }

  bus->fault = false;
  u32 value = 0;
  if constexpr (Width == 1) {
    value = bus_read8(bus, addr);
  } else if constexpr (Width == 2) {
    value = bus_read16(bus, addr);
  } else {
    value = bus_read32(bus, addr);
  }

  // The documented load cost includes the one-cycle issue; the fetch cost is
  // already part of this step. ps1_docs/cpu/cpuspecifications.md
  cpu->cycles += bus_data_cycles(bus, addr) - 1u;

  if (bus->fault) {
    take_exception(cpu, EXC_DBE, addr);
    return false;
  }

  if constexpr (Sign && Width == 1) {
    value = (u32)(s32)(s8)value;
  } else if constexpr (Sign && Width == 2) {
    value = (u32)(s32)(s16)value;
  }

  *out = value;
  return true;
}

template <u32 Width>
static bool store_bus(Cpu* cpu, Bus* bus, u32 addr, u32 value) {
  static_assert(Width == 1 || Width == 2 || Width == 4);
  if constexpr (Width > 1) {
    if ((addr & (Width - 1u)) != 0) {
      take_exception(cpu, EXC_ADES, addr);
      return false;
    }
  }

  if ((cpu->cop0[COP0_SR] & SR_ISC) != 0) {
    bus->fault = false;
    icache_write(cpu, bus, addr, value);
    return true;
  }

  bus->fault = false;
  if constexpr (Width == 1) {
    bus_write8(bus, addr, value);
  } else if constexpr (Width == 2) {
    bus_write16(bus, addr, value);
  } else {
    bus_write32(bus, addr, value);
  }

  if (bus->fault) {
    take_exception(cpu, EXC_DBE, addr);
    return false;
  }
  return true;
}

static bool load_mem(Cpu* cpu, Bus* bus, u32 addr, u32 width, bool sign,
                     u32* out) {
  switch (width) {
  case 1:
    return sign ? load_bus<1, true>(cpu, bus, addr, out)
                : load_bus<1, false>(cpu, bus, addr, out);
  case 2:
    return sign ? load_bus<2, true>(cpu, bus, addr, out)
                : load_bus<2, false>(cpu, bus, addr, out);
  case 4:
    return sign ? load_bus<4, true>(cpu, bus, addr, out)
                : load_bus<4, false>(cpu, bus, addr, out);
  default:
    NOTREACHED();
    return false;
  }
}

static bool store_mem(Cpu* cpu, Bus* bus, u32 addr, u32 width, u32 value) {
  switch (width) {
  case 1:
    return store_bus<1>(cpu, bus, addr, value);
  case 2:
    return store_bus<2>(cpu, bus, addr, value);
  case 4:
    return store_bus<4>(cpu, bus, addr, value);
  default:
    NOTREACHED();
    return false;
  }
}

static void queue_load(Cpu* cpu, u32 reg, u32 value) {
  cpu->pending_load.reg = reg;
  cpu->pending_load.value = value;
  cpu->pending_load.valid = true;
  // A newer load to the same register suppresses the older pending write.
  cpu->written_mask |= 1u << reg;
}

// The unaligned load/store instructions read one aligned word and merge the
// addressed bytes with the register or memory value. `shift` is
// (addr & 3) * 8. ps1_docs/cpu/cpuspecifications.md
static bool read_aligned_word(Cpu* cpu, Bus* bus, u32 addr, u32* word) {
  u32 const aligned = addr & ~3u;
  bus->fault = false;
  *word = bus_read32(bus, aligned);
  cpu->cycles += bus_data_cycles(bus, aligned) - 1u;
  if (bus->fault) {
    take_exception(cpu, EXC_DBE, addr);
    return false;
  }
  return true;
}

// LWL/LWR merge into the value the destination register had before the load.
static u32 load_merge_base(Cpu* cpu, u32 reg) {
  return (cpu->previous_load.valid && cpu->previous_load.reg == reg)
             ? cpu->previous_load.value
             : get_gpr(cpu, reg);
}

static u32 merge_lwl(u32 existing, u32 word, u32 shift) {
  u32 mask = 0x00FFFFFFu >> shift;
  return (existing & mask) | (word << (24 - shift));
}

static u32 merge_lwr(u32 existing, u32 word, u32 shift) {
  u32 mask = 0xFFFFFF00u << (24 - shift);
  return (existing & mask) | (word >> shift);
}

static u32 merge_swl(u32 word, u32 data, u32 shift) {
  u32 mem_mask = 0xFFFFFF00u << shift;
  return (word & mem_mask) | (data >> (24 - shift));
}

static u32 merge_swr(u32 word, u32 data, u32 shift) {
  u32 mem_mask = 0x00FFFFFFu >> (24 - shift);
  return (word & mem_mask) | (data << shift);
}

static void op_illegal(Cpu* cpu, Bus*, InstFields) {
  take_exception(cpu, EXC_RI, 0);
}

// SPECIAL

static void sp_sll(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rt) << f.sa);
}

static void sp_srl(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rt) >> f.sa);
}

static void sp_sra(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, (u32)((s32)get_gpr(cpu, f.rt) >> f.sa));
}

static void sp_sllv(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rt) << (get_gpr(cpu, f.rs) & 31));
}

static void sp_srlv(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rt) >> (get_gpr(cpu, f.rs) & 31));
}

static void sp_srav(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd,
          (u32)((s32)get_gpr(cpu, f.rt) >> (get_gpr(cpu, f.rs) & 31)));
}

static void sp_jr(Cpu* cpu, Bus*, InstFields f) {
  branch_set(cpu, get_gpr(cpu, f.rs), true);
}

static void sp_jalr(Cpu* cpu, Bus*, InstFields f) {
  u32 target = get_gpr(cpu, f.rs);
  set_gpr(cpu, f.rd, cpu->current_pc + 8);
  branch_set(cpu, target, true);
}

static void sp_syscall(Cpu* cpu, Bus*, InstFields) {
  take_exception(cpu, EXC_SYS, 0);
}

static void sp_break(Cpu* cpu, Bus*, InstFields) {
  take_exception(cpu, EXC_BP, 0);
}

static void wait_muldiv(Cpu* cpu) {
  if (cpu->muldiv_ready > cpu->cycles_total) {
    cpu->cycles += (u32)(cpu->muldiv_ready - cpu->cycles_total);
  }
}

static u32 mul_latency(u32 rs, bool is_signed) {
  u32 magnitude = rs;
  if (is_signed) {
    s32 value = (s32)rs;
    magnitude = value < 0 ? (u32)(-(s64)value) : (u32)value;
  }
  if (magnitude <= 0x7FFu) {
    return 6;
  }
  if (magnitude <= 0xFFFFFu) {
    return 9;
  }
  return 13;
}

static void sp_mfhi(Cpu* cpu, Bus*, InstFields f) {
  wait_muldiv(cpu);
  set_gpr(cpu, f.rd, cpu->hi);
}

static void sp_mthi(Cpu* cpu, Bus*, InstFields f) {
  cpu->muldiv_ready = 0;
  cpu->hi = get_gpr(cpu, f.rs);
}

static void sp_mflo(Cpu* cpu, Bus*, InstFields f) {
  wait_muldiv(cpu);
  set_gpr(cpu, f.rd, cpu->lo);
}

static void sp_mtlo(Cpu* cpu, Bus*, InstFields f) {
  cpu->muldiv_ready = 0;
  cpu->lo = get_gpr(cpu, f.rs);
}

static void sp_mult(Cpu* cpu, Bus*, InstFields f) {
  u32 const rs = get_gpr(cpu, f.rs);
  u32 const rt = get_gpr(cpu, f.rt);
  s64 value = (s64)(s32)rs * (s64)(s32)rt;
  u64 bits = (u64)value;
  cpu->lo = (u32)bits;
  cpu->hi = (u32)(bits >> 32);
  cpu->muldiv_ready = cpu->cycles_total + cpu->cycles + mul_latency(rs, true);
}

static void sp_multu(Cpu* cpu, Bus*, InstFields f) {
  u32 const rs = get_gpr(cpu, f.rs);
  u32 const rt = get_gpr(cpu, f.rt);
  u64 value = (u64)rs * (u64)rt;
  cpu->lo = (u32)value;
  cpu->hi = (u32)(value >> 32);
  cpu->muldiv_ready = cpu->cycles_total + cpu->cycles + mul_latency(rs, false);
}

static void sp_div(Cpu* cpu, Bus*, InstFields f) {
  s32 numerator = (s32)get_gpr(cpu, f.rs);
  s32 denominator = (s32)get_gpr(cpu, f.rt);
  if (denominator == 0) {
    cpu->lo = numerator < 0 ? 1u : 0xFFFFFFFFu;
    cpu->hi = (u32)numerator;
  } else if (numerator == (s32)0x80000000 && denominator == -1) {
    cpu->lo = 0x80000000u;
    cpu->hi = 0;
  } else {
    cpu->lo = (u32)(numerator / denominator);
    cpu->hi = (u32)(numerator % denominator);
  }
  cpu->muldiv_ready = cpu->cycles_total + cpu->cycles + 36;
}

static void sp_divu(Cpu* cpu, Bus*, InstFields f) {
  u32 numerator = get_gpr(cpu, f.rs);
  u32 denominator = get_gpr(cpu, f.rt);
  if (denominator == 0) {
    cpu->lo = 0xFFFFFFFFu;
    cpu->hi = numerator;
  } else {
    cpu->lo = numerator / denominator;
    cpu->hi = numerator % denominator;
  }
  cpu->muldiv_ready = cpu->cycles_total + cpu->cycles + 36;
}

static void sp_add(Cpu* cpu, Bus*, InstFields f) {
  s64 value = (s64)(s32)get_gpr(cpu, f.rs) + (s64)(s32)get_gpr(cpu, f.rt);
  if (value > 0x7FFFFFFFll || value < -0x80000000ll) {
    take_exception(cpu, EXC_OVF, 0);
    return;
  }
  set_gpr(cpu, f.rd, (u32)value);
}

static void sp_addu(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rs) + get_gpr(cpu, f.rt));
}

static void sp_sub(Cpu* cpu, Bus*, InstFields f) {
  s64 value = (s64)(s32)get_gpr(cpu, f.rs) - (s64)(s32)get_gpr(cpu, f.rt);
  if (value > 0x7FFFFFFFll || value < -0x80000000ll) {
    take_exception(cpu, EXC_OVF, 0);
    return;
  }
  set_gpr(cpu, f.rd, (u32)value);
}

static void sp_subu(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rs) - get_gpr(cpu, f.rt));
}

static void sp_and(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rs) & get_gpr(cpu, f.rt));
}

static void sp_or(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rs) | get_gpr(cpu, f.rt));
}

static void sp_xor(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rs) ^ get_gpr(cpu, f.rt));
}

static void sp_nor(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, ~(get_gpr(cpu, f.rs) | get_gpr(cpu, f.rt)));
}

static void sp_slt(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd,
          (s32)get_gpr(cpu, f.rs) < (s32)get_gpr(cpu, f.rt) ? 1u : 0u);
}

static void sp_sltu(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rs) < get_gpr(cpu, f.rt) ? 1u : 0u);
}

// Decoded directly rather than through a function-pointer table: the arms are
// static functions and the compiler can inline them at a call site whose target
// it knows. `openspec/changes/fast-core/design.md` records the reasoning.
static void op_special(Cpu* cpu, Bus* bus, InstFields f) {
  switch (f.funct) {
  case 0x00:
    sp_sll(cpu, bus, f);
    break;
  case 0x02:
    sp_srl(cpu, bus, f);
    break;
  case 0x03:
    sp_sra(cpu, bus, f);
    break;
  case 0x04:
    sp_sllv(cpu, bus, f);
    break;
  case 0x06:
    sp_srlv(cpu, bus, f);
    break;
  case 0x07:
    sp_srav(cpu, bus, f);
    break;
  case 0x08:
    sp_jr(cpu, bus, f);
    break;
  case 0x09:
    sp_jalr(cpu, bus, f);
    break;
  case 0x0C:
    sp_syscall(cpu, bus, f);
    break;
  case 0x0D:
    sp_break(cpu, bus, f);
    break;
  case 0x10:
    sp_mfhi(cpu, bus, f);
    break;
  case 0x11:
    sp_mthi(cpu, bus, f);
    break;
  case 0x12:
    sp_mflo(cpu, bus, f);
    break;
  case 0x13:
    sp_mtlo(cpu, bus, f);
    break;
  case 0x18:
    sp_mult(cpu, bus, f);
    break;
  case 0x19:
    sp_multu(cpu, bus, f);
    break;
  case 0x1A:
    sp_div(cpu, bus, f);
    break;
  case 0x1B:
    sp_divu(cpu, bus, f);
    break;
  case 0x20:
    sp_add(cpu, bus, f);
    break;
  case 0x21:
    sp_addu(cpu, bus, f);
    break;
  case 0x22:
    sp_sub(cpu, bus, f);
    break;
  case 0x23:
    sp_subu(cpu, bus, f);
    break;
  case 0x24:
    sp_and(cpu, bus, f);
    break;
  case 0x25:
    sp_or(cpu, bus, f);
    break;
  case 0x26:
    sp_xor(cpu, bus, f);
    break;
  case 0x27:
    sp_nor(cpu, bus, f);
    break;
  case 0x2A:
    sp_slt(cpu, bus, f);
    break;
  case 0x2B:
    sp_sltu(cpu, bus, f);
    break;
  default:
    op_illegal(cpu, bus, f);
    break;
  }
}

// Branches and jumps

static void op_j(Cpu* cpu, Bus*, InstFields f) {
  u32 target = ((cpu->current_pc + 4) & 0xF0000000u) | (f.target << 2);
  branch_set(cpu, target, true);
}

static void op_jal(Cpu* cpu, Bus*, InstFields f) {
  u32 target = ((cpu->current_pc + 4) & 0xF0000000u) | (f.target << 2);
  set_gpr(cpu, 31, cpu->current_pc + 8);
  branch_set(cpu, target, true);
}

static void op_beq(Cpu* cpu, Bus*, InstFields f) {
  bool take = get_gpr(cpu, f.rs) == get_gpr(cpu, f.rt);
  branch_set(cpu, branch_target(cpu, f), take);
}

static void op_bne(Cpu* cpu, Bus*, InstFields f) {
  bool take = get_gpr(cpu, f.rs) != get_gpr(cpu, f.rt);
  branch_set(cpu, branch_target(cpu, f), take);
}

// Every opcode 01h encoding is a conditional branch on the PS1. `rt` bit 0
// selects the condition (0: branch when rs < 0, 1: branch when rs >= 0) and
// bits 1-4 select the link form when they encode 10h. The link is written even
// when the branch is not taken, and the condition uses rs from before the link.
// ps1_docs/cpu/cpuspecifications.md
static void op_regimm(Cpu* cpu, Bus*, InstFields f) {
  u32 rs_value = get_gpr(cpu, f.rs);
  bool bgez = (f.rt & 1u) != 0;
  bool take = ((s32)rs_value < 0) ^ bgez;
  if ((f.rt & 0x1Eu) == 0x10u) {
    set_gpr(cpu, 31, cpu->current_pc + 8);
  }
  branch_set(cpu, branch_target(cpu, f), take);
}

static void op_blez(Cpu* cpu, Bus*, InstFields f) {
  branch_set(cpu, branch_target(cpu, f), (s32)get_gpr(cpu, f.rs) <= 0);
}

static void op_bgtz(Cpu* cpu, Bus*, InstFields f) {
  branch_set(cpu, branch_target(cpu, f), (s32)get_gpr(cpu, f.rs) > 0);
}

// Immediate

static void op_addi(Cpu* cpu, Bus*, InstFields f) {
  s64 value = (s64)(s32)get_gpr(cpu, f.rs) + (s64)(s32)(s16)f.imm;
  if (value > 0x7FFFFFFFll || value < -0x80000000ll) {
    take_exception(cpu, EXC_OVF, 0);
    return;
  }
  set_gpr(cpu, f.rt, (u32)value);
}

static void op_addiu(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rt, get_gpr(cpu, f.rs) + imm_se(f));
}

static void op_slti(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rt, (s32)get_gpr(cpu, f.rs) < (s32)imm_se(f) ? 1u : 0u);
}

static void op_sltiu(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rt, get_gpr(cpu, f.rs) < imm_se(f) ? 1u : 0u);
}

static void op_andi(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rt, get_gpr(cpu, f.rs) & f.imm);
}

static void op_ori(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rt, get_gpr(cpu, f.rs) | f.imm);
}

static void op_xori(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rt, get_gpr(cpu, f.rs) ^ f.imm);
}

static void op_lui(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rt, f.imm << 16);
}

// Loads

static void op_lb(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 value = 0;
  if (load_bus<1, true>(cpu, bus, addr, &value)) {
    queue_load(cpu, f.rt, value);
  }
}

static void op_lh(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 value = 0;
  if (load_bus<2, true>(cpu, bus, addr, &value)) {
    queue_load(cpu, f.rt, value);
  }
}

static void op_lw(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 value = 0;
  if (load_bus<4, false>(cpu, bus, addr, &value)) {
    queue_load(cpu, f.rt, value);
  }
}

static void op_lbu(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 value = 0;
  if (load_bus<1, false>(cpu, bus, addr, &value)) {
    queue_load(cpu, f.rt, value);
  }
}

static void op_lhu(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 value = 0;
  if (load_bus<2, false>(cpu, bus, addr, &value)) {
    queue_load(cpu, f.rt, value);
  }
}

static void op_lwl(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 word = 0;
  if (!read_aligned_word(cpu, bus, addr, &word)) {
    return;
  }
  u32 value = merge_lwl(load_merge_base(cpu, f.rt), word, (addr & 3u) * 8);
  queue_load(cpu, f.rt, value);
}

static void op_lwr(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 word = 0;
  if (!read_aligned_word(cpu, bus, addr, &word)) {
    return;
  }
  u32 value = merge_lwr(load_merge_base(cpu, f.rt), word, (addr & 3u) * 8);
  queue_load(cpu, f.rt, value);
}

// Stores

static void op_sb(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  store_bus<1>(cpu, bus, addr, get_gpr(cpu, f.rt));
}

static void op_sh(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  store_bus<2>(cpu, bus, addr, get_gpr(cpu, f.rt));
}

static void op_sw(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  store_bus<4>(cpu, bus, addr, get_gpr(cpu, f.rt));
}

static void op_swl(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 word = 0;
  if (!read_aligned_word(cpu, bus, addr, &word)) {
    return;
  }
  u32 new_word = merge_swl(word, get_gpr(cpu, f.rt), (addr & 3u) * 8);
  store_bus<4>(cpu, bus, addr & ~3u, new_word);
}

static void op_swr(Cpu* cpu, Bus* bus, InstFields f) {
  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 word = 0;
  if (!read_aligned_word(cpu, bus, addr, &word)) {
    return;
  }
  u32 new_word = merge_swr(word, get_gpr(cpu, f.rt), (addr & 3u) * 8);
  store_bus<4>(cpu, bus, addr & ~3u, new_word);
}

// Coprocessors

static bool cop_enabled(Cpu* cpu, u32 index) {
  u32 bit = SR_CU0 << index;
  return (cpu->cop0[COP0_SR] & bit) != 0;
}

static void op_cop0(Cpu* cpu, Bus*, InstFields f) {
  switch (f.rs) {
  case 0:
    // PRID is a read-only constant, not storage.
    set_gpr(cpu, f.rt, f.rd == COP0_PRID ? CPU_PRID_VALUE : cpu->cop0[f.rd]);
    break;
  case 4:
    if (f.rd == COP0_CAUSE) {
      // Only the software interrupt lines are writable; the pending
      // field is driven by the devices. ps1_docs/cpu/cpuspecifications.md
      u32 cause = cpu->cop0[COP0_CAUSE];
      cpu->cop0[COP0_CAUSE] = (cause & ~(CAUSE_IP0 | CAUSE_IP1)) |
                              (get_gpr(cpu, f.rt) & (CAUSE_IP0 | CAUSE_IP1));
      refresh_irq_pending(cpu);
    } else if (f.rd != COP0_PRID) {
      cpu->cop0[f.rd] = get_gpr(cpu, f.rt);
      if (f.rd == COP0_SR) {
        refresh_irq_pending(cpu);
      }
    }
    break;
  case 8: {
    // BC0F always branches; BC0T never does.
    // ps1_docs/cpu/cpuspecifications.md, COP0 Misc
    if (!cop_enabled(cpu, 0)) {
      take_exception(cpu, EXC_CPU, 0, 0);
      break;
    }
    branch_set(cpu, branch_target(cpu, f), (f.rt & 1u) == 0);
    break;
  }
  case 16:
    if (f.funct == 0x10) {
      u32 sr = cpu->cop0[COP0_SR];
      cpu->cop0[COP0_SR] = (sr & ~0x0Fu) | ((sr >> 2) & 0x0Fu);
      refresh_irq_pending(cpu);
    } else {
      take_exception(cpu, EXC_RI, 0);
    }
    break;
  default:
    // The PS1 leaves unimplemented COP0 encodings as no-ops.
    break;
  }
}

static void op_cop1(Cpu* cpu, Bus*, InstFields f) {
  if (!cop_enabled(cpu, 1)) {
    take_exception(cpu, EXC_CPU, 0, 1);
    return;
  }
  if (f.rs == 0) {
    set_gpr(cpu, f.rt, 0);
  }
}

static void op_cop2(Cpu* cpu, Bus*, InstFields f) {
  if (!cop_enabled(cpu, 2)) {
    take_exception(cpu, EXC_CPU, 0, 2);
    return;
  }

  switch (f.rs) {
  case 0:
    queue_load(cpu, f.rt, gte_read_data(&cpu->gte, f.rd));
    break;
  case 2:
    queue_load(cpu, f.rt, gte_read_control(&cpu->gte, f.rd + 32));
    break;
  case 4:
    gte_write_data(&cpu->gte, f.rd, get_gpr(cpu, f.rt));
    break;
  case 6:
    gte_write_control(&cpu->gte, f.rd + 32, get_gpr(cpu, f.rt));
    break;
  case 8: {
    // No coprocessor drives the condition input, so BC2F always branches
    // and BC2T never does. ps1_docs/cpu/cpuspecifications.md
    bool take = (f.rt & 1u) == 0;
    branch_set(cpu, branch_target(cpu, f), take);
    break;
  }
  default:
    if (f.rs >= 16) {
      u32 command = ((f.rs & 0xFu) << 21) | (f.rt << 16) | (f.rd << 11) |
                    (f.sa << 6) | f.funct;
      gte_execute(&cpu->gte, command);
      cpu->cycles += gte_command_cycles(command);
    }
    break;
  }
}

static void op_cop3(Cpu* cpu, Bus*, InstFields f) {
  if (!cop_enabled(cpu, 3)) {
    take_exception(cpu, EXC_CPU, 0, 3);
    return;
  }
  if (f.rs == 0) {
    set_gpr(cpu, f.rt, 0);
  }
}

static void op_lwc(Cpu* cpu, Bus*, InstFields, u32 index) {
  // The conformance ROM expects a no-op when the coprocessor is enabled
  // (testSwc0Enabled); the ps1_docs line requiring an unconditional CpU
  // conflicts with that and is recorded in design.md.
  if (!cop_enabled(cpu, index)) {
    take_exception(cpu, EXC_CPU, 0, index);
  }
}

static void op_swc(Cpu* cpu, Bus*, InstFields, u32 index) {
  if (!cop_enabled(cpu, index)) {
    take_exception(cpu, EXC_CPU, 0, index);
  }
}

static void op_lwc0(Cpu* c, Bus* b, InstFields f) { op_lwc(c, b, f, 0); }
static void op_lwc1(Cpu* c, Bus* b, InstFields f) { op_lwc(c, b, f, 1); }
static void op_lwc3(Cpu* c, Bus* b, InstFields f) { op_lwc(c, b, f, 3); }
static void op_swc0(Cpu* c, Bus* b, InstFields f) { op_swc(c, b, f, 0); }
static void op_swc1(Cpu* c, Bus* b, InstFields f) { op_swc(c, b, f, 1); }
static void op_swc3(Cpu* c, Bus* b, InstFields f) { op_swc(c, b, f, 3); }

static void op_lwc2(Cpu* cpu, Bus* bus, InstFields f) {
  if (!cop_enabled(cpu, 2)) {
    take_exception(cpu, EXC_CPU, 0, 2);
    return;
  }

  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 value = 0;
  if (load_bus<4, false>(cpu, bus, addr, &value)) {
    gte_write_data(&cpu->gte, f.rt, value);
  }
}

static void op_swc2(Cpu* cpu, Bus* bus, InstFields f) {
  if (!cop_enabled(cpu, 2)) {
    take_exception(cpu, EXC_CPU, 0, 2);
    return;
  }

  u32 addr = get_gpr(cpu, f.rs) + imm_se(f);
  store_bus<4>(cpu, bus, addr, gte_read_data(&cpu->gte, f.rt));
}

static void execute(Cpu* cpu, Bus* bus, u32 inst) {
  InstFields f = decode_fields(inst);
  switch (inst >> 26) {
  case 0x00:
    op_special(cpu, bus, f);
    break;
  case 0x01:
    op_regimm(cpu, bus, f);
    break;
  case 0x02:
    op_j(cpu, bus, f);
    break;
  case 0x03:
    op_jal(cpu, bus, f);
    break;
  case 0x04:
    op_beq(cpu, bus, f);
    break;
  case 0x05:
    op_bne(cpu, bus, f);
    break;
  case 0x06:
    op_blez(cpu, bus, f);
    break;
  case 0x07:
    op_bgtz(cpu, bus, f);
    break;
  case 0x08:
    op_addi(cpu, bus, f);
    break;
  case 0x09:
    op_addiu(cpu, bus, f);
    break;
  case 0x0A:
    op_slti(cpu, bus, f);
    break;
  case 0x0B:
    op_sltiu(cpu, bus, f);
    break;
  case 0x0C:
    op_andi(cpu, bus, f);
    break;
  case 0x0D:
    op_ori(cpu, bus, f);
    break;
  case 0x0E:
    op_xori(cpu, bus, f);
    break;
  case 0x0F:
    op_lui(cpu, bus, f);
    break;
  case 0x10:
    op_cop0(cpu, bus, f);
    break;
  case 0x11:
    op_cop1(cpu, bus, f);
    break;
  case 0x12:
    op_cop2(cpu, bus, f);
    break;
  case 0x13:
    op_cop3(cpu, bus, f);
    break;
  case 0x20:
    op_lb(cpu, bus, f);
    break;
  case 0x21:
    op_lh(cpu, bus, f);
    break;
  case 0x22:
    op_lwl(cpu, bus, f);
    break;
  case 0x23:
    op_lw(cpu, bus, f);
    break;
  case 0x24:
    op_lbu(cpu, bus, f);
    break;
  case 0x25:
    op_lhu(cpu, bus, f);
    break;
  case 0x26:
    op_lwr(cpu, bus, f);
    break;
  case 0x28:
    op_sb(cpu, bus, f);
    break;
  case 0x29:
    op_sh(cpu, bus, f);
    break;
  case 0x2A:
    op_swl(cpu, bus, f);
    break;
  case 0x2B:
    op_sw(cpu, bus, f);
    break;
  case 0x2E:
    op_swr(cpu, bus, f);
    break;
  case 0x30:
    op_lwc0(cpu, bus, f);
    break;
  case 0x31:
    op_lwc1(cpu, bus, f);
    break;
  case 0x32:
    op_lwc2(cpu, bus, f);
    break;
  case 0x33:
    op_lwc3(cpu, bus, f);
    break;
  case 0x38:
    op_swc0(cpu, bus, f);
    break;
  case 0x39:
    op_swc1(cpu, bus, f);
    break;
  case 0x3A:
    op_swc2(cpu, bus, f);
    break;
  case 0x3B:
    op_swc3(cpu, bus, f);
    break;
  default:
    op_illegal(cpu, bus, f);
    break;
  }
}

void cpu_reset(Cpu* cpu) {
  DCHECK(cpu);
  mem_zero(cpu, (iz)sizeof(*cpu));
  gte_reset(&cpu->gte);
  cpu->pc = CPU_RESET_PC;
  cpu->next_pc = CPU_RESET_PC + 4;
  cpu->current_pc = CPU_RESET_PC;
}

static u32 cpu_finish_step(Cpu* cpu) {
  u32 cycles = cpu->cycles ? cpu->cycles : 1;
  cpu->cycles_total += cycles;
  return cycles;
}

u32 cpu_step(Cpu* cpu, Bus* bus) {
  DCHECK(cpu);
  DCHECK(bus);

  cpu->cycles = 1;
  u32 fetch_pc = cpu->pc;
  cpu->current_pc = fetch_pc;
  cpu->exception_taken = false;
  cpu->in_delay_slot = cpu->delay_next;
  cpu->delay_next = false;

  // Resolve the fetch page once for both the cycle cost and the word load.
  // Fast RAM/BIOS pages are recorded in page_cycles, so the cost lookup needs
  // no extra address classification; slow pages fall back to the bus helper.
  u32 const fetch_page_index = fetch_pc >> BUS_PAGE_SHIFT;
  u8* fetch_page = bus->read_page[fetch_page_index];
  if (fetch_page != nullptr) [[likely]] {
    if (bus_is_cached(fetch_pc)) {
      cpu->cycles = 1;
    } else {
      u8 cost = bus->page_cycles[fetch_page_index];
      cpu->cycles = cost ? cost : 7;
    }
  } else {
    cpu->cycles = bus_fetch_cycles(bus, fetch_pc);
  }
  check_interrupt(cpu, bus);
  if (cpu->exception_taken) {
    return cpu_finish_step(cpu);
  }

  if ((fetch_pc & 3u) != 0) {
    take_exception(cpu, EXC_ADEL, fetch_pc);
    return cpu_finish_step(cpu);
  }

  u32 inst = 0;
  if (fetch_page != nullptr) [[likely]] {
    bus->fault = false;
    mem_copy(&inst, fetch_page + (fetch_pc & BUS_PAGE_MASK), (iz)sizeof(inst));
  } else {
    inst = bus_fetch32(bus, fetch_pc);
  }
  if (bus->fault) {
    take_exception(cpu, EXC_IBE, fetch_pc);
    return cpu_finish_step(cpu);
  }

  PendingLoad previous = cpu->pending_load;
  cpu->pending_load.valid = false;
  cpu->previous_load = previous;

  cpu->pc = cpu->next_pc;
  cpu->next_pc = cpu->pc + 4;

  cpu->written_mask = 0;
  execute(cpu, bus, inst);

  // A write to the register during this instruction cancels the pending load,
  // so the delay-slot value never becomes visible.
  // ps1_docs/cpu/cpuspecifications.md
  if (!cpu->exception_taken && previous.valid &&
      (cpu->written_mask & (1u << previous.reg)) == 0) {
    set_gpr(cpu, previous.reg, previous.value);
  }
  cpu->previous_load.valid = false;
  // `in_delay_slot` describes the instruction just executed. The next step
  // derives it from `delay_next`, so clearing it here keeps the single-step
  // and block paths in the same state.
  cpu->in_delay_slot = false;
  return cpu_finish_step(cpu);
}

// Cold-path entry points used by the JIT. The hot paths inline the same
// semantics; these wrappers exist so a slow or faulting op has one
// implementation to call. ps1_docs/cpu/cpuspecifications.md
u32 cpu_jit_load(Cpu* cpu, Bus* bus, u32 addr, u32 size_sign) {
  DCHECK(cpu);
  DCHECK(bus);
  u32 width = size_sign & 7u;
  bool sign = (size_sign & 8u) != 0;
  u32 value = 0;
  if (!load_mem(cpu, bus, addr, width, sign, &value)) {
    return 0;
  }
  return value;
}

bool cpu_jit_store(Cpu* cpu, Bus* bus, u32 addr, u32 size_sign, u32 value) {
  DCHECK(cpu);
  DCHECK(bus);
  return store_mem(cpu, bus, addr, size_sign & 7u, value);
}

bool cpu_jit_gte(Cpu* cpu, u32 command, u32 pc) {
  DCHECK(cpu);
  if (!cop_enabled(cpu, 2)) {
    cpu->current_pc = pc;
    take_exception(cpu, EXC_CPU, 0, 2);
    return false;
  }
  gte_execute(&cpu->gte, command);
  cpu->cycles_total += gte_command_cycles(command);
  return true;
}

void cpu_jit_muldiv(Cpu* cpu, u32 rs, u32 rt, u32 kind) {
  DCHECK(cpu);
  switch (kind) {
  case 0: {
    s64 value = (s64)(s32)rs * (s64)(s32)rt;
    u64 bits = (u64)value;
    cpu->lo = (u32)bits;
    cpu->hi = (u32)(bits >> 32);
    cpu->muldiv_ready = cpu->cycles_total + mul_latency(rs, true);
    break;
  }
  case 1: {
    u64 value = (u64)rs * (u64)rt;
    cpu->lo = (u32)value;
    cpu->hi = (u32)(value >> 32);
    cpu->muldiv_ready = cpu->cycles_total + mul_latency(rs, false);
    break;
  }
  case 2: {
    s32 numerator = (s32)rs;
    s32 denominator = (s32)rt;
    if (denominator == 0) {
      cpu->lo = numerator < 0 ? 1u : 0xFFFFFFFFu;
      cpu->hi = (u32)numerator;
    } else if (numerator == (s32)0x80000000 && denominator == -1) {
      cpu->lo = 0x80000000u;
      cpu->hi = 0;
    } else {
      cpu->lo = (u32)(numerator / denominator);
      cpu->hi = (u32)(numerator % denominator);
    }
    cpu->muldiv_ready = cpu->cycles_total + 36;
    break;
  }
  case 3: {
    if (rt == 0) {
      cpu->lo = 0xFFFFFFFFu;
      cpu->hi = rs;
    } else {
      cpu->lo = rs / rt;
      cpu->hi = rs % rt;
    }
    cpu->muldiv_ready = cpu->cycles_total + 36;
    break;
  }
  default:
    NOTREACHED();
    break;
  }
}

// Hot architectural state for the specialized block runner. The general
// registers stay in Cpu; these fields are the per-op bookkeeping that would
// otherwise round-trip through memory for every instruction.
struct BlockState {
  u32 pc;
  u32 next_pc;
  u32 current_pc;
  u32 cycles;
  u64 cycles_total;
  PendingLoad pending_load;
  PendingLoad previous_load;
  u32 written_mask;
  bool in_delay_slot;
  bool delay_next;
  bool exception_taken;
  bool branch_taken;
};

static SLOP_FORCEINLINE void block_state_load(BlockState* state,
                                              Cpu const* cpu) {
  state->pc = cpu->pc;
  state->next_pc = cpu->next_pc;
  state->current_pc = cpu->current_pc;
  state->cycles = cpu->cycles;
  state->cycles_total = cpu->cycles_total;
  state->pending_load = cpu->pending_load;
  state->previous_load = cpu->previous_load;
  state->written_mask = cpu->written_mask;
  state->in_delay_slot = cpu->in_delay_slot;
  state->delay_next = cpu->delay_next;
  state->exception_taken = cpu->exception_taken;
  state->branch_taken = cpu->branch_taken;
}

static SLOP_FORCEINLINE void block_state_store(Cpu* cpu,
                                               BlockState const* state) {
  cpu->pc = state->pc;
  cpu->next_pc = state->next_pc;
  cpu->current_pc = state->current_pc;
  cpu->cycles = state->cycles;
  cpu->cycles_total = state->cycles_total;
  cpu->pending_load = state->pending_load;
  cpu->previous_load = state->previous_load;
  cpu->written_mask = state->written_mask;
  cpu->in_delay_slot = state->in_delay_slot;
  cpu->delay_next = state->delay_next;
  cpu->exception_taken = state->exception_taken;
  cpu->branch_taken = state->branch_taken;
}

// Writes resident block state back to Cpu and clears the delay-slot bit that
// describes the just-executed instruction, matching cpu_run_block's exit.
static SLOP_FORCEINLINE void
block_state_flush(Cpu* cpu, BlockState const* state, bool* live) {
  if (*live) {
    block_state_store(cpu, state);
    cpu->in_delay_slot = false;
    *live = false;
  }
}

static SLOP_FORCEINLINE void state_set_gpr(Cpu* cpu, BlockState* state,
                                           u32 index, u32 value) {
  if (index != 0) {
    cpu->gpr[index] = value;
    state->written_mask |= 1u << index;
  }
}

static SLOP_FORCEINLINE void state_branch(BlockState* state, u32 target,
                                          bool take) {
  state->delay_next = true;
  state->branch_taken = take;
  if (take) {
    state->next_pc = target;
  }
}

static SLOP_FORCEINLINE bool block_execute_local(Cpu* cpu, CachedOp const* op,
                                                 BlockState* state, u32 pc) {
  switch ((BlockOp)op->id) {
  case BlockOp::Nop:
    break;
  case BlockOp::Sll:
    state_set_gpr(cpu, state, op->rd, get_gpr(cpu, op->rt) << op->sa);
    break;
  case BlockOp::Srl:
    state_set_gpr(cpu, state, op->rd, get_gpr(cpu, op->rt) >> op->sa);
    break;
  case BlockOp::Sra:
    state_set_gpr(cpu, state, op->rd,
                  (u32)((s32)get_gpr(cpu, op->rt) >> op->sa));
    break;
  case BlockOp::Sllv:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rt) << (get_gpr(cpu, op->rs) & 31u));
    break;
  case BlockOp::Srlv:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rt) >> (get_gpr(cpu, op->rs) & 31u));
    break;
  case BlockOp::Srav:
    state_set_gpr(
        cpu, state, op->rd,
        (u32)((s32)get_gpr(cpu, op->rt) >> (get_gpr(cpu, op->rs) & 31u)));
    break;
  case BlockOp::Addu:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rs) + get_gpr(cpu, op->rt));
    break;
  case BlockOp::Subu:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rs) - get_gpr(cpu, op->rt));
    break;
  case BlockOp::And:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rs) & get_gpr(cpu, op->rt));
    break;
  case BlockOp::Or:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rs) | get_gpr(cpu, op->rt));
    break;
  case BlockOp::Xor:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rs) ^ get_gpr(cpu, op->rt));
    break;
  case BlockOp::Nor:
    state_set_gpr(cpu, state, op->rd,
                  ~(get_gpr(cpu, op->rs) | get_gpr(cpu, op->rt)));
    break;
  case BlockOp::Slt:
    state_set_gpr(cpu, state, op->rd,
                  (s32)get_gpr(cpu, op->rs) < (s32)get_gpr(cpu, op->rt) ? 1u
                                                                        : 0u);
    break;
  case BlockOp::Sltu:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rs) < get_gpr(cpu, op->rt) ? 1u : 0u);
    break;
  case BlockOp::Addiu:
    state_set_gpr(cpu, state, op->rt, get_gpr(cpu, op->rs) + op->aux);
    break;
  case BlockOp::Slti:
    state_set_gpr(cpu, state, op->rt,
                  (s32)get_gpr(cpu, op->rs) < (s32)op->aux ? 1u : 0u);
    break;
  case BlockOp::Sltiu:
    state_set_gpr(cpu, state, op->rt, get_gpr(cpu, op->rs) < op->aux ? 1u : 0u);
    break;
  case BlockOp::Andi:
    state_set_gpr(cpu, state, op->rt, get_gpr(cpu, op->rs) & op->aux);
    break;
  case BlockOp::Ori:
    state_set_gpr(cpu, state, op->rt, get_gpr(cpu, op->rs) | op->aux);
    break;
  case BlockOp::Xori:
    state_set_gpr(cpu, state, op->rt, get_gpr(cpu, op->rs) ^ op->aux);
    break;
  case BlockOp::Lui:
    state_set_gpr(cpu, state, op->rt, op->aux << 16);
    break;
  case BlockOp::Jr:
    state_branch(state, get_gpr(cpu, op->rs), true);
    break;
  case BlockOp::Jalr: {
    u32 target = get_gpr(cpu, op->rs);
    state_set_gpr(cpu, state, op->rd, pc + 8);
    state_branch(state, target, true);
    break;
  }
  case BlockOp::J:
    state_branch(state, op->aux, true);
    break;
  case BlockOp::Jal:
    state_set_gpr(cpu, state, 31, pc + 8);
    state_branch(state, op->aux, true);
    break;
  case BlockOp::Beq:
    state_branch(state, op->aux, get_gpr(cpu, op->rs) == get_gpr(cpu, op->rt));
    break;
  case BlockOp::Bne:
    state_branch(state, op->aux, get_gpr(cpu, op->rs) != get_gpr(cpu, op->rt));
    break;
  case BlockOp::Blez:
    state_branch(state, op->aux, (s32)get_gpr(cpu, op->rs) <= 0);
    break;
  case BlockOp::Bgtz:
    state_branch(state, op->aux, (s32)get_gpr(cpu, op->rs) > 0);
    break;
  case BlockOp::Regimm: {
    u32 rs_value = get_gpr(cpu, op->rs);
    bool bgez = (op->rt & 1u) != 0;
    bool take = ((s32)rs_value < 0) ^ bgez;
    if ((op->rt & 0x1Eu) == 0x10u) {
      state_set_gpr(cpu, state, 31, pc + 8);
    }
    state_branch(state, op->aux, take);
    break;
  }
  default:
    return false;
  }
  return true;
}

// One op's architectural bookkeeping, shared by the block interpreter and the
// phase-1 JIT backend. Returns Continue when the op completed, Immediate when
// the scheduler must service a device boundary, or Exception when an exception
// was raised.
static JitStepResult step_cached_op(Cpu* cpu, Bus* bus,
                                    CachedBlock const* block, u32 index) {
  CachedOp const* op = &block->ops[index];
  cpu->current_pc = block->pc + 4u * index;
  cpu->exception_taken = false;
  cpu->in_delay_slot = cpu->delay_next;
  cpu->delay_next = false;
  cpu->cycles = op->fetch_cycles;

  PendingLoad previous = cpu->pending_load;
  cpu->pending_load.valid = false;
  cpu->previous_load = previous;

  cpu->pc = cpu->next_pc;
  cpu->next_pc = cpu->pc + 4;
  cpu->written_mask = 0;

  execute(cpu, bus, block->words[index]);

  if (!cpu->exception_taken && previous.valid &&
      (cpu->written_mask & (1u << previous.reg)) == 0) {
    set_gpr(cpu, previous.reg, previous.value);
  }
  cpu->previous_load.valid = false;

  if (cpu->pending_load.valid) {
    if (op->load_mode == BLOCK_LOAD_IMMEDIATE) {
      set_gpr(cpu, cpu->pending_load.reg, cpu->pending_load.value);
      cpu->pending_load.valid = false;
    } else if (op->load_mode == BLOCK_LOAD_CANCEL) {
      cpu->pending_load.valid = false;
    }
  }

  cpu->cycles_total += cpu->cycles ? cpu->cycles : 1;
  if (cpu->exception_taken) {
    return JitStepResult::Exception;
  }
  if (bus->immediate) {
    return JitStepResult::Immediate;
  }
  return JitStepResult::Continue;
}

u32 cpu_jit_step_op(Cpu* cpu, Bus* bus, CachedBlock const* block, u32 index) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(block);
  DCHECK(index < block->count);
  return (u32)step_cached_op(cpu, bus, block, index);
}

// The local non-memory ops cannot take an exception or queue a load, so the
// only cross-op state they need is the previous load's deferred commit.
static SLOP_FORCEINLINE void block_finish_local(Cpu* cpu, BlockState* state,
                                                PendingLoad previous) {
  if (previous.valid && (state->written_mask & (1u << previous.reg)) == 0) {
    state_set_gpr(cpu, state, previous.reg, previous.value);
  }
  state->previous_load.valid = false;
}

// Handles the common aligned load/store ops directly in the block-state path
// when the access lands in a fast RAM/BIOS page and isolated mode is off. Any
// misalignment, slow/device page, or isolated-cache access returns false so
// the caller takes the existing full `step_cached_op` path unchanged.
static SLOP_FORCEINLINE bool
block_run_fast_mem(Cpu* cpu, Bus* bus, CachedOp const* op, BlockState* state) {
  if ((op->flags & (BLOCK_OP_LOADS | BLOCK_OP_STORE)) == 0) {
    return false;
  }
  if ((cpu->cop0[COP0_SR] & SR_ISC) != 0) {
    return false;
  }

  u32 width = 4;
  bool sign = false;
  bool store = false;
  switch ((BlockOp)op->id) {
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
    break;
  case BlockOp::Sb:
    width = 1;
    store = true;
    break;
  case BlockOp::Sh:
    width = 2;
    store = true;
    break;
  case BlockOp::Sw:
    store = true;
    break;
  default:
    return false;
  }

  u32 const addr = get_gpr(cpu, op->rs) + op->aux;
  if (width > 1 && (addr & (width - 1u)) != 0) {
    return false;
  }
  u32 const page_index = addr >> BUS_PAGE_SHIFT;
  u8* page = store ? bus->write_page[page_index] : bus->read_page[page_index];
  if (page == nullptr) {
    return false;
  }

  u32 load_data_cycles = 0;
  if (!store) {
    u8 cost = bus->page_cycles[page_index];
    load_data_cycles = (cost ? cost : 7) - 1u;
  }

  state->delay_next = false;
  PendingLoad previous = state->pending_load;
  state->pending_load.valid = false;
  state->previous_load = previous;
  state->pc = state->next_pc;
  state->next_pc = state->pc + 4;
  state->written_mask = 0;

  bus->fault = false;
  u8* ptr = page + (addr & BUS_PAGE_MASK);
  if (store) {
    u32 value = get_gpr(cpu, op->rt);
    if (width == 1) {
      ptr[0] = (u8)value;
    } else if (width == 2) {
      u16 half = (u16)value;
      mem_copy(ptr, &half, (iz)sizeof(half));
    } else {
      mem_copy(ptr, &value, (iz)sizeof(value));
    }
  } else {
    u32 value;
    if (width == 1) {
      value = ptr[0];
    } else if (width == 2) {
      u16 half;
      mem_copy(&half, ptr, (iz)sizeof(half));
      value = half;
    } else {
      mem_copy(&value, ptr, (iz)sizeof(value));
    }
    if (sign) {
      if (width == 1) {
        value = (u32)(s32)(s8)value;
      } else {
        value = (u32)(s32)(s16)value;
      }
    }
    u32 const reg = op->rt;
    state->pending_load.reg = reg;
    state->pending_load.value = value;
    state->pending_load.valid = true;
    state->written_mask |= 1u << reg;
  }

  block_finish_local(cpu, state, previous);

  if (!store && state->pending_load.valid) {
    if (op->load_mode == BLOCK_LOAD_IMMEDIATE) {
      state_set_gpr(cpu, state, state->pending_load.reg,
                    state->pending_load.value);
      state->pending_load.valid = false;
    } else if (op->load_mode == BLOCK_LOAD_CANCEL) {
      state->pending_load.valid = false;
    }
  }

  u32 const fetch_cycles = (u32)op->fetch_cycles ? (u32)op->fetch_cycles : 1u;
  u32 const cycles = fetch_cycles + load_data_cycles;
  state->cycles = cycles;
  state->cycles_total += cycles;
  return true;
}

// Runs one block's ops against `state`, whose pc/next_pc/current_pc describe
// the block entry (architectural pc = block->pc, next_pc = block->pc + 4).
// Returns true when the block stopped on an exception or an immediate device
// boundary, with `state` reloaded from the architectural CPU. The caller owns
// the state load/store so a chained runner can keep it resident across blocks.
template <bool SideExit>
static bool block_run_ops(Cpu* cpu, Bus* bus, CachedBlock const* block,
                          BlockState* state) {
  state->exception_taken = false;
  bool stopped = false;
  bool cold_stop = false;

  for (u8 i = 0; i < block->count; i++) {
    CachedOp const* op = &block->ops[i];

    bool handled = false;
    if ((op->flags & BLOCK_OP_LOCAL) != 0) {
      state->delay_next = false;
      PendingLoad previous = state->pending_load;
      state->pending_load.valid = false;
      state->previous_load = previous;
      state->pc = state->next_pc;
      state->next_pc = state->pc + 4;
      state->written_mask = 0;

      block_execute_local(cpu, op, state, block->pc + 4u * i);
      block_finish_local(cpu, state, previous);
      state->cycles_total += (u32)op->fetch_cycles ? (u32)op->fetch_cycles : 1;
      handled = true;
    } else if (block_run_fast_mem(cpu, bus, op, state)) {
      handled = true;
    }
    if (!handled) {
      // The existing handler switch performs its own per-op bookkeeping
      // and must see the state left by the previous local op.
      block_state_store(cpu, state);
      if (step_cached_op(cpu, bus, block, i) != JitStepResult::Continue) {
        block_state_load(state, cpu);
        stopped = true;
        cold_stop = true;
        break;
      }
      block_state_load(state, cpu);
    }

    if constexpr (SideExit) {
      if ((op->flags & BLOCK_OP_SIDE_EXIT) != 0 && state->branch_taken) {
        u32 target = block->ops[i - 1].aux;
        state->pc = target;
        state->next_pc = target + 4;
        state->current_pc = block->pc + 4u * i;
        if ((op->flags & BLOCK_OP_LOCAL) != 0) {
          state->cycles = op->fetch_cycles;
        }
        state->delay_next = false;
        state->in_delay_slot = false;
        stopped = true;
        break;
      }
    }
  }

  if (!stopped && block->count != 0) {
    state->current_pc = block->pc + 4u * (u32)(block->count - 1);
    if ((block->ops[block->count - 1].flags & BLOCK_OP_LOCAL) != 0) {
      state->cycles = block->ops[block->count - 1].fetch_cycles;
    }
  }
  return cold_stop;
}

static SLOP_FORCEINLINE bool block_run_ops_dispatch(Cpu* cpu, Bus* bus,
                                                    CachedBlock const* block,
                                                    BlockState* state) {
  if (block->side_exit_count != 0) {
    return block_run_ops<true>(cpu, bus, block, state);
  }
  return block_run_ops<false>(cpu, bus, block, state);
}

template <bool SideExit>
static u32 cpu_run_block_impl(Cpu* cpu, Bus* bus, CachedBlock const* block) {
  u64 start = cpu->cycles_total;
  BlockState state;
  block_state_load(&state, cpu);
  block_run_ops<SideExit>(cpu, bus, block, &state);

  // The delay-slot bit describes the instruction just executed, not the next
  // fetch. A block always includes its branch's slot, so the next fetch is a
  // normal instruction and must not be forced onto the single-step path.
  block_state_store(cpu, &state);
  cpu->in_delay_slot = false;
  return (u32)(cpu->cycles_total - start);
}

u32 cpu_run_block(Cpu* cpu, Bus* bus, CachedBlock const* block) {
  if (block->side_exit_count != 0) {
    return cpu_run_block_impl<true>(cpu, bus, block);
  }
  return cpu_run_block_impl<false>(cpu, bus, block);
}

static void stats_record(ExecutionStats* stats, u64* tier_ns, u64* tier_cycles,
                         u64 start_ns, u64 start_cycles, Cpu* cpu, Bus* bus,
                         u32 pc) {
  u64 cycles = cpu->cycles_total - start_cycles;
  *tier_ns += stats->now_ticks() - start_ns;
  *tier_cycles += cycles;
  if (bus_fetch_is_ram(bus, pc)) {
    stats->ram_cycles += cycles;
  } else if (bus_fetch_is_bios(bus, pc)) {
    stats->bios_cycles += cycles;
  } else {
    u32 paddr = pc & 0x1FFFFFFFu;
    if (paddr < 0x10000u) {
      stats->low_ram_cycles += cycles;
    } else if (paddr >= BUS_SCRATCH_BASE &&
               paddr < BUS_SCRATCH_BASE + BUS_SCRATCH_SIZE) {
      stats->scratch_cycles += cycles;
    } else {
      stats->other_cycles += cycles;
    }
  }
}

static void cpu_step_timed(Cpu* cpu, Bus* bus, ExecutionStats* stats) {
  if (stats == nullptr) {
    cpu_step(cpu, bus);
    return;
  }
  u32 pc = cpu->pc;
  u64 start_ns = stats->now_ticks();
  u64 start_cycles = cpu->cycles_total;
  cpu_step(cpu, bus);
  stats_record(stats, &stats->precise_ticks, &stats->precise_cycles, start_ns,
               start_cycles, cpu, bus, pc);
}

static CachedBlock* predict_chain_block(CachedBlock* previous, u32 pc,
                                        u32 code_gen, u32 map_gen,
                                        bool trace) {
  if (previous == nullptr) {
    return nullptr;
  }
  CachedBlock* predicted = previous->chain_block;
  if (predicted == nullptr || predicted->pc != pc ||
      predicted->generation != code_gen ||
      predicted->map_generation != map_gen || predicted->count == 0 ||
      ((predicted->flags & BLOCK_FLAG_TRACE) != 0) != trace ||
      (predicted->flags & BLOCK_FLAG_LOW_RAM) != 0) {
    return nullptr;
  }
  return predicted;
}

// Services a pending enabled interrupt before a block's first instruction.
// EPC must identify that instruction, not the last one from the previous
// block. Charges the interrupted fetch (and any interrupt-time GTE command)
// the same way cpu_step does and returns true when an exception was taken.
static bool block_entry_interrupt(Cpu* cpu, Bus* bus, u32 current_pc) {
  cpu->current_pc = current_pc;
  cpu->cycles = 0;
  cpu->exception_taken = false;
  check_interrupt(cpu, bus);
  if (!cpu->exception_taken) {
    return false;
  }
  cpu->cycles += bus_fetch_cycles(bus, cpu->current_pc);
  cpu->cycles_total += cpu->cycles ? cpu->cycles : 1;
  return true;
}

// Interpreter-only scheduled loop. Consecutive cacheable blocks keep their
// architectural state in a stack-local BlockState instead of writing it back
// to Cpu and reloading it at every block boundary. Cpu is synchronized before
// a single-step instruction, an interrupt check, a watch stop, or a return,
// and cold ops inside a block still synchronize through step_cached_op.
static CpuRunStop cpu_run_chained(Cpu* cpu, Bus* bus, CodeCache* cache,
                                  u64 deadline, CpuWatch watch) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(cache);
  u32 const code_gen = bus->code_generation;
  u32 const map_gen = bus->map_generation;
  bool const trace = cache->trace;
  CachedBlock* previous = nullptr;
  BlockState state{};
  bool state_live = false;

  for (;;) {
    if ((state_live ? state.cycles_total : cpu->cycles_total) >= deadline) {
      break;
    }
    u32 pc = state_live ? state.pc : cpu->pc;
    if (watch_hit(watch, pc)) {
      if (watch.ack != nullptr && *watch.ack) {
        *watch.ack = false;
      } else {
        block_state_flush(cpu, &state, &state_live);
        return CpuRunStop::WatchPc;
      }
    }

    // Continuing from a completed block leaves the state normalized: pc is
    // the next instruction, next_pc is pc + 4, and no delay slot is pending.
    // The block cache entry is checked against the run's generations, so a
    // predicted successor also skips the fetch-eligibility lookup.
    CachedBlock* block = nullptr;
    if (state_live) {
      block = predict_chain_block(previous, pc, code_gen, map_gen, trace);
    }
    if (block == nullptr) {
      // A delay-slot entry, a non-linear successor, an isolated-mode fetch,
      // or a non-cacheable fetch uses the exact single-step path.
      bool single_step;
      if (state_live) {
        single_step = state.in_delay_slot || state.next_pc != pc + 4;
      } else {
        single_step = cpu->in_delay_slot || cpu->next_pc != cpu->pc + 4;
      }
      if (!single_step && (cpu->cop0[COP0_SR] & SR_ISC) != 0) {
        single_step = true;
      }
      if (!single_step && !bus_fetch_is_cacheable(bus, pc)) {
        single_step = true;
      }
      if (single_step) {
        block_state_flush(cpu, &state, &state_live);
        previous = nullptr;
        cpu_step(cpu, bus);
        if (bus->immediate) {
          return CpuRunStop::Immediate;
        }
        continue;
      }
      block = code_cache_lookup(cache, bus, pc, watch.pc, watch.count);
      if (block == nullptr) {
        block_state_flush(cpu, &state, &state_live);
        previous = nullptr;
        cpu_step(cpu, bus);
        if (bus->immediate) {
          return CpuRunStop::Immediate;
        }
        continue;
      }
    }
    if (previous != nullptr && previous->chain_block != block) {
      previous->chain_block = block;
    }
    previous = block;

    // The interrupt check happens before the block's first instruction.
    // EPC must identify that instruction, not the last one from the
    // previous block.
    if (cpu->irq_pending != 0) {
      block_state_flush(cpu, &state, &state_live);
      if (block_entry_interrupt(cpu, bus, pc)) {
        previous = nullptr;
        continue;
      }
    }

    if (!state_live) {
      block_state_load(&state, cpu);
      state_live = true;
    }
    if (block_run_ops_dispatch(cpu, bus, block, &state)) {
      // Exception or device boundary: the block stopped early with the state
      // synced back through the cold op. Let the scheduler-style loop handle
      // the next fetch.
      block_state_flush(cpu, &state, &state_live);
      previous = nullptr;
      if (bus->immediate) {
        return CpuRunStop::Immediate;
      }
      continue;
    }
    if ((block->flags & BLOCK_FLAG_WRITES_SR) != 0) {
      // A COP0 SR write or RFE changes the execution mode; return to the
      // scheduler check before selecting the next block.
      block_state_flush(cpu, &state, &state_live);
      previous = nullptr;
      continue;
    }
    // The delay-slot bit describes the instruction just executed, not the
    // next fetch, matching cpu_run_block's exit state.
    state.in_delay_slot = false;
  }

  block_state_flush(cpu, &state, &state_live);
  return CpuRunStop::Budget;
}

static void cpu_run_stats_add_scheduler(CodeCache* cache, u64 start_ns) {
  ExecutionStats* stats = cache->stats;
  if (stats == nullptr || stats->now_ticks == nullptr) {
    return;
  }
  u64 const elapsed = stats->now_ticks() - start_ns;
  stats->total_ticks += elapsed;
  stats->scheduler_ticks += elapsed;
}

// Clears the optional compiled-code state attached to one block. Kept in one
// place so the map-changed and retired-block paths cannot drift apart.
static void block_clear_jit_state(CachedBlock* block) {
  block->jit_entry = nullptr;
  block->jit_chain_entry = nullptr;
  block->jit_span_rx = nullptr;
  block->jit_body_entry = nullptr;
  block->jit_next_pc = 0;
  block->jit_next_pc2 = 0;
  block->jit_next_block = nullptr;
  block->jit_next_block2 = nullptr;
  block->jit_state = JitState::None;
  block->hot = 0;
}

// Reconcilies compiled code with the current guest generations. Runs only at a
// safe session boundary where no compiled code is executing.
static void cpu_run_reconcile_cache(Bus* bus, CodeCache* cache) {
  if (cache->jit == nullptr) {
    return;
  }
  if (cache->jit_generation == bus->code_generation &&
      cache->jit_map_generation == bus->map_generation) {
    return;
  }
  bool const map_changed = cache->jit_map_generation != bus->map_generation;
  if (map_changed) {
    cache->jit_ras_top = 0;
    mem_zero(cache->jit_ras_pc, (iz)sizeof(cache->jit_ras_pc));
    mem_zero(cache->jit_ras_block, (iz)sizeof(cache->jit_ras_block));
    for (u32 i = 0; i < cache->compiled_count; i++) {
      CachedBlock* block = &cache->blocks[cache->compiled_blocks[i]];
      block_clear_jit_state(block);
      block->compiled_index = BLOCK_NO_INDEX;
    }
    cache->compiled_count = 0;
    cache->jit->flush(cache->jit->ctx);
    if (cache->jit->clear_slow != nullptr) {
      cache->jit->clear_slow(cache->jit->ctx);
    }
  } else {
    bool const can_retire = cache->jit->retire != nullptr;
    for (u32 position = 0; position < cache->compiled_count;) {
      CachedBlock* block = &cache->blocks[cache->compiled_blocks[position]];
      if (block->jit_entry != nullptr &&
          block->map_generation == bus->map_generation &&
          code_cache_words_match(block, bus)) {
        position++;
        continue;
      }
      if (can_retire && block->jit_span_rx != nullptr) {
        cache->jit->retire(cache->jit->ctx, block->jit_span_rx);
      }
      block_clear_jit_state(block);
      u32 const last = cache->compiled_count - 1u;
      u16 const last_block = cache->compiled_blocks[last];
      cache->compiled_count = last;
      if (position != last) {
        cache->compiled_blocks[position] = last_block;
        cache->blocks[last_block].compiled_index = (u16)position;
      }
      block->compiled_index = BLOCK_NO_INDEX;
    }
  }
  cache->jit_generation = bus->code_generation;
  cache->jit_map_generation = bus->map_generation;
}

void cpu_run_session_begin(Cpu* cpu, Bus* bus, CodeCache* cache,
                           CpuWatch watch) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(cache);

  ExecutionStats* stats = cache->stats;
  if (stats != nullptr && stats->now_ticks == nullptr) {
    stats = nullptr;
  }
  u64 const start_ns = stats ? stats->now_ticks() : 0;

  cpu_run_reconcile_cache(bus, cache);
  // Safe point for span reclamation: no compiled code is executing on this
  // thread, so retired spans can be released and registries compacted.
  if (cache->jit != nullptr && cache->jit->reclaim != nullptr) {
    cache->jit->reclaim(cache->jit->ctx);
  }
  if (cache->jit != nullptr && cache->jit->bind != nullptr) {
    cache->jit->bind(cache->jit->ctx, bus);
  }
  cache->jit_watch_pc = watch.pc;
  cache->jit_watch_count = watch.count;
  refresh_irq_pending(cpu);
  if (stats != nullptr) {
    cpu_run_stats_add_scheduler(cache, start_ns);
  }
}

void cpu_run_session_end(Cpu* cpu, Bus* bus, CodeCache* cache) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(cache);
  (void)cpu;
  (void)bus;

  ExecutionStats* stats = cache->stats;
  if (stats != nullptr && stats->now_ticks == nullptr) {
    stats = nullptr;
  }
  u64 const start_ns = stats ? stats->now_ticks() : 0;
  if (cache->jit != nullptr && cache->jit->bind != nullptr &&
      cache->jit->unbind != nullptr) {
    cache->jit->unbind(cache->jit->ctx);
  }
  if (stats != nullptr) {
    cpu_run_stats_add_scheduler(cache, start_ns);
  }
}

CpuRunStop cpu_run_prepared(Cpu* cpu, Bus* bus, CodeCache* cache,
                            u64 deadline, CpuWatch watch) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(cache);

  ExecutionStats* stats = cache->stats;
  if (stats != nullptr && stats->now_ticks == nullptr) {
    stats = nullptr;
  }
  u64 const stats_start_ns = stats ? stats->now_ticks() : 0;
  u64 const stats_tiers_before =
      stats ? stats->jit_ticks + stats->block_ticks + stats->precise_ticks : 0;
  DEFER({
    if (stats != nullptr) {
      u64 total = stats->now_ticks() - stats_start_ns;
      stats->total_ticks += total;
      u64 attributed = stats->jit_ticks + stats->block_ticks +
                       stats->precise_ticks - stats_tiers_before;
      stats->scheduler_ticks += total > attributed ? total - attributed : 0;
    }
  });

  // The JIT-off, unprofiled path is the common headless and game-interpreter
  // configuration: run consecutive cached blocks with resident state.
  if (stats == nullptr && cache->enabled && cache->jit == nullptr) {
    return cpu_run_chained(cpu, bus, cache, deadline, watch);
  }

  if (cache->jit != nullptr &&
      (cache->jit_generation != bus->code_generation ||
       cache->jit_map_generation != bus->map_generation)) {
    return CpuRunStop::CacheInvalidated;
  }
  bool const chain_blocks = cache->jit == nullptr;
  CachedBlock* previous = nullptr;

  while (cpu->cycles_total < deadline) {
    if (watch_hit(watch, cpu->pc)) {
      if (watch.ack != nullptr && *watch.ack) {
        *watch.ack = false;
      } else {
        return CpuRunStop::WatchPc;
      }
    }

    // A delay-slot entry, a non-linear successor, or a non-RAM fetch uses
    // the exact single-step path.
    if (!cache->enabled) {
      previous = nullptr;
      cpu_step_timed(cpu, bus, stats);
      if (bus->immediate) {
        return CpuRunStop::Immediate;
      }
      continue;
    }

    if (cpu->in_delay_slot || cpu->next_pc != cpu->pc + 4 ||
        (cpu->cop0[COP0_SR] & SR_ISC) != 0 ||
        !bus_fetch_is_cacheable(bus, cpu->pc)) {
      previous = nullptr;
      cpu_step_timed(cpu, bus, stats);
      if (bus->immediate) {
        return CpuRunStop::Immediate;
      }
      continue;
    }

    CachedBlock* block = nullptr;
    if (chain_blocks) {
      block = predict_chain_block(previous, cpu->pc, bus->code_generation,
                                  bus->map_generation, cache->trace);
    }
    if (block == nullptr) {
      block = code_cache_lookup(cache, bus, cpu->pc, watch.pc, watch.count);
    }
    if (!block) {
      previous = nullptr;
      cpu_step_timed(cpu, bus, stats);
      if (bus->immediate) {
        return CpuRunStop::Immediate;
      }
      continue;
    }
    if (chain_blocks && previous != nullptr && previous->chain_block != block) {
      previous->chain_block = block;
    }
    previous = block;

    // The interrupt check happens before the block's first instruction.
    // EPC must identify that instruction, not the last one from the
    // previous block. Only take the exception path when an enabled source is
    // pending; it charges the interrupted fetch (and any interrupt-time GTE
    // command) the same way cpu_step does.
    if (cpu->irq_pending != 0) {
      if (block_entry_interrupt(cpu, bus, cpu->pc)) {
        previous = nullptr;
        continue;
      }
    }

    // Compile an eligible block on its first entry. The interpreter remains
    // the fallback for an ineligible block or a failed translation.
    if (cache->jit != nullptr) {
      (void)code_cache_compile_jit(cache, bus, block);
    }

    if (cache->jit != nullptr && block->jit_entry != nullptr) {
      u32 (*entry)(Cpu*, Bus*, CodeCache*, u64) =
          (u32 (*)(Cpu*, Bus*, CodeCache*, u64))block->jit_entry;
      if (stats == nullptr) {
        entry(cpu, bus, cache, deadline);
      } else {
        u64 start_ns = stats->now_ticks();
        u64 start_cycles = cpu->cycles_total;
        entry(cpu, bus, cache, deadline);
        stats_record(stats, &stats->jit_ticks, &stats->jit_cycles, start_ns,
                     start_cycles, cpu, bus, block->pc);
      }
    } else if (stats == nullptr) {
      cpu_run_block(cpu, bus, block);
    } else {
      u64 start_ns = stats->now_ticks();
      u64 start_cycles = cpu->cycles_total;
      cpu_run_block(cpu, bus, block);
      stats_record(stats, &stats->block_ticks, &stats->block_cycles, start_ns,
                   start_cycles, cpu, bus, block->pc);
    }
    if (bus->immediate) {
      return CpuRunStop::Immediate;
    }
    if ((block->flags & BLOCK_FLAG_WRITES_SR) != 0) {
      previous = nullptr;
    }
  }
  return CpuRunStop::Budget;
}

CpuRunStop cpu_run_until(Cpu* cpu, Bus* bus, CodeCache* cache, u64 deadline,
                         CpuWatch watch) {
  cpu_run_session_begin(cpu, bus, cache, watch);
  DEFER({ cpu_run_session_end(cpu, bus, cache); });
  return cpu_run_prepared(cpu, bus, cache, deadline, watch);
}
