#include "cpu.h"

#include "block_cache.h"

enum : u32 {
  INSTRUCTION_BYTES = 4u,
  RETURN_ADDRESS_OFFSET = 8u,
  PHYSICAL_ADDRESS_MASK = 0x1FFFFFFFu,
  JUMP_PAGE_MASK = 0xF0000000u,
  WATCH_HASH_MULTIPLIER = 0x9E3779B1u,
  WATCH_HASH_SHIFT = 26u,
  SHIFT_AMOUNT_MASK = 31u,
  MUL_SMALL_MAGNITUDE = 0x7FFu,
  MUL_MEDIUM_MAGNITUDE = 0xFFFFFu,
  MUL_LATENCY_SMALL = 6u,
  MUL_LATENCY_MEDIUM = 9u,
  MUL_LATENCY_LARGE = 13u,
  DIV_LATENCY = 36u,
  MIN_INSTRUCTION_CYCLES = 1u,
  DEFAULT_PAGE_FETCH_CYCLES = 7u,
  JIT_ACCESS_SIZE_MASK = 7u,
  JIT_ACCESS_SIGN_BIT = 8u,
  REGIMM_BGEZ_BIT = 1u,
  REGIMM_LINK_MASK = 0x1Eu,
  REGIMM_LINK_VALUE = 0x10u,
  MULDIV_KIND_MULT = 0,
  MULDIV_KIND_MULTU = 1,
  MULDIV_KIND_DIV = 2,
  MULDIV_KIND_DIVU = 3,
};

static_assert((1u << (32u - WATCH_HASH_SHIFT)) == CPU_WATCH_HASH_SLOTS,
              "watch hash shift must index the slot table");

enum : u32 {
  OP_SPECIAL = 0x00,
  OP_REGIMM = 0x01,
  OP_J = 0x02,
  OP_JAL = 0x03,
  OP_BEQ = 0x04,
  OP_BNE = 0x05,
  OP_BLEZ = 0x06,
  OP_BGTZ = 0x07,
  OP_ADDI = 0x08,
  OP_ADDIU = 0x09,
  OP_SLTI = 0x0A,
  OP_SLTIU = 0x0B,
  OP_ANDI = 0x0C,
  OP_ORI = 0x0D,
  OP_XORI = 0x0E,
  OP_LUI = 0x0F,
  OP_COP0 = 0x10,
  OP_COP1 = 0x11,
  OP_COP2 = 0x12,
  OP_COP3 = 0x13,
  OP_LB = 0x20,
  OP_LH = 0x21,
  OP_LWL = 0x22,
  OP_LW = 0x23,
  OP_LBU = 0x24,
  OP_LHU = 0x25,
  OP_LWR = 0x26,
  OP_SB = 0x28,
  OP_SH = 0x29,
  OP_SWL = 0x2A,
  OP_SW = 0x2B,
  OP_SWR = 0x2E,
  OP_LWC0 = 0x30,
  OP_LWC1 = 0x31,
  OP_LWC2 = 0x32,
  OP_LWC3 = 0x33,
  OP_SWC0 = 0x38,
  OP_SWC1 = 0x39,
  OP_SWC2 = 0x3A,
  OP_SWC3 = 0x3B,
};

enum : u32 {
  SPECIAL_SLL = 0x00,
  SPECIAL_SRL = 0x02,
  SPECIAL_SRA = 0x03,
  SPECIAL_SLLV = 0x04,
  SPECIAL_SRLV = 0x06,
  SPECIAL_SRAV = 0x07,
  SPECIAL_JR = 0x08,
  SPECIAL_JALR = 0x09,
  SPECIAL_SYSCALL = 0x0C,
  SPECIAL_BREAK = 0x0D,
  SPECIAL_MFHI = 0x10,
  SPECIAL_MTHI = 0x11,
  SPECIAL_MFLO = 0x12,
  SPECIAL_MTLO = 0x13,
  SPECIAL_MULT = 0x18,
  SPECIAL_MULTU = 0x19,
  SPECIAL_DIV = 0x1A,
  SPECIAL_DIVU = 0x1B,
  SPECIAL_ADD = 0x20,
  SPECIAL_ADDU = 0x21,
  SPECIAL_SUB = 0x22,
  SPECIAL_SUBU = 0x23,
  SPECIAL_AND = 0x24,
  SPECIAL_OR = 0x25,
  SPECIAL_XOR = 0x26,
  SPECIAL_NOR = 0x27,
  SPECIAL_SLT = 0x2A,
  SPECIAL_SLTU = 0x2B,
};

enum : u32 {
  COP_RS_MFC = 0x00,
  COP0_RS_MFC0 = 0x00,
  COP0_RS_MTC0 = 0x04,
  COP0_RS_BC0 = 0x08,
  COP0_RS_RFE = 0x10,
  COP0_FUNCT_RFE = 0x10,
};

enum : u32 {
  COP2_RS_MFC2 = 0x00,
  COP2_RS_CFC2 = 0x02,
  COP2_RS_MTC2 = 0x04,
  COP2_RS_CTC2 = 0x06,
  COP2_RS_BC2 = 0x08,
  COP2_RS_COMMAND_BASE = 0x10,
};

static inline u32 get_gpr(Cpu* cpu, u32 index) { return cpu->gpr[index]; }

static inline bool cpu_in_isolated_mode(Cpu const* cpu) {
  return (cpu->cop0[COP0_SR] & SR_ISC) != 0;
}

static inline u32 sign_extend_byte(u32 value) { return (u32)(s32)(s8)value; }

static inline u32 sign_extend_half(u32 value) { return (u32)(s32)(s16)value; }

static inline u32 page_fetch_cycles(u8 cost) {
  return cost ? (u32)cost : DEFAULT_PAGE_FETCH_CYCLES;
}

static inline u32 minimum_cycles(u32 cycles) {
  return cycles ? cycles : MIN_INSTRUCTION_CYCLES;
}

static inline u32 op_fetch_cycles(CachedOp const* op) {
  u32 const cycles = op->fetch_cycles;
  return cycles ? cycles : MIN_INSTRUCTION_CYCLES;
}

// Cached interrupt predicate: nonzero when SR.IEC is set and a masked pending
// CAUSE bit is set. Keeping the result in the CPU turns an idle block-entry
// check into one load and a branch.
static inline u32 irq_pending_bits(u32 sr, u32 cause) {
  if ((sr & SR_IEC) == 0) {
    return 0;
  }
  return cause & sr & CAUSE_IP_MASK;
}

static inline u32 irq_pending_from_cpu(Cpu const* cpu) {
  return irq_pending_bits(cpu->cop0[COP0_SR], cpu->cop0[COP0_CAUSE]);
}

static inline void refresh_irq_pending(Cpu* cpu) {
  cpu->irq_pending = irq_pending_from_cpu(cpu);
}

void cpu_refresh_irq_pending(Cpu* cpu) {
  DCHECK(cpu);
  refresh_irq_pending(cpu);
}

static inline u32 watch_hash_slot(u32 pc) {
  return (pc * WATCH_HASH_MULTIPLIER) >> WATCH_HASH_SHIFT;
}

bool cpu_watch_hash_build(u32 const* pc, iz count, u32* slots) {
  DCHECK(slots);
  if (count > (iz)(CPU_WATCH_HASH_SLOTS / 2)) {
    return false;
  }
  mem_zero(slots, (iz)(CPU_WATCH_HASH_SLOTS * sizeof(u32)));
  for (iz i = 0; i < count; i++) {
    u32 const entry = pc[i] | 1u;
    u32 slot = watch_hash_slot(pc[i]);
    while (slots[slot] != 0) {
      slot = (slot + 1u) & (CPU_WATCH_HASH_SLOTS - 1u);
    }
    slots[slot] = entry;
  }
  return true;
}

static inline bool watch_hash_hit(u32 const* hash, u32 pc) {
  u32 slot = watch_hash_slot(pc);
  for (;;) {
    u32 const entry = hash[slot];
    if (entry == 0) {
      return false;
    }
    if (entry == (pc | 1u)) {
      return true;
    }
    slot = (slot + 1u) & (CPU_WATCH_HASH_SLOTS - 1u);
  }
}

static inline bool watch_hit(CpuWatch const& watch, u32 pc) {
  if (watch.hash != nullptr) {
    return watch_hash_hit(watch.hash, pc);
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

static bool exception_has_badvaddr(u32 code) {
  return code == EXC_ADEL || code == EXC_ADES;
}

static void take_exception(Cpu* cpu, u32 code, u32 badvaddr, u32 ce = 0) {
  bool const delay = cpu->in_delay_slot;
  u32 const epc = delay ? cpu->current_pc - INSTRUCTION_BYTES : cpu->current_pc;

  // A load that was still in its delay slot when the exception arrived
  // completes while the handler runs, so both the saved context and the
  // re-executed delay slot observe the loaded value.
  // ps1_docs/cpu/cpuspecifications.md (Caution - Load Delay)
  if (cpu->previous_load.valid) {
    set_gpr(cpu, cpu->previous_load.reg, cpu->previous_load.value);
    cpu->previous_load.valid = false;
  }
  if (cpu->pending_load.valid) {
    set_gpr(cpu, cpu->pending_load.reg, cpu->pending_load.value);
    cpu->pending_load.valid = false;
  }

  // ps1_docs/cpu/cpuspecifications.md, cop0r13 (CAUSE)
  u32 cause = cpu->cop0[COP0_CAUSE];
  cause = (cause & ~(CAUSE_CODE_MASK | CAUSE_CE_MASK)) |
          (code << CAUSE_CODE_SHIFT) | ((ce & 3u) << CAUSE_CE_SHIFT);
  if (delay) {
    cause |= CAUSE_BD;
    cause = (cause & ~CAUSE_BT) | (cpu->branch_taken ? CAUSE_BT : 0u);
  } else {
    cause &= ~(CAUSE_BD | CAUSE_BT);
  }
  cpu->cop0[COP0_CAUSE] = cause;
  cpu->cop0[COP0_EPC] = epc;

  if (exception_has_badvaddr(code)) {
    cpu->cop0[COP0_BADVADDR] = badvaddr;
  }

  // current -> previous, previous -> old, old cleared, matching rfe's inverse.
  // ps1_docs/cpu/cpuspecifications.md (SR bit table)
  u32 const sr = cpu->cop0[COP0_SR];
  cpu->cop0[COP0_SR] =
      (sr & ~SR_MODE_MASK) | ((sr & SR_MODE_STACK_MASK) << SR_MODE_SHIFT);
  refresh_irq_pending(cpu);

  cpu->pc = CPU_EXCEPTION_VECTOR;
  cpu->next_pc = (u32)CPU_EXCEPTION_VECTOR + INSTRUCTION_BYTES;
  cpu->in_delay_slot = false;
  cpu->delay_next = false;
  cpu->exception_taken = true;
}

static void execute(Cpu* cpu, Bus* bus, u32 inst);

// ps1_docs/cpu/cpuspecifications.md, "Interrupts vs GTE Commands": an
// interrupt taken on a COP2 command executes the command anyway, and EPC
// still points at it so the BIOS handler can advance past it.
static bool is_gte_command(u32 inst) {
  u32 const rs = (inst >> INST_RS_SHIFT) & INST_REG_MASK;
  return (inst >> 26) == OP_COP2 && rs >= COP2_RS_COMMAND_BASE;
}

static void check_interrupt(Cpu* cpu, Bus* bus) {
  // The software interrupt lines (IP0/IP1) are driven by CAUSE bits 8-9 and
  // masked by SR bits 8-9; the interrupt controller drives IP2 through SR bit
  // 10. ps1_docs/cpu/cpuspecifications.md, cop0r13 and SR bit table.
  u32 const sr = cpu->cop0[COP0_SR];
  if (irq_pending_bits(sr, cpu->cop0[COP0_CAUSE]) == 0) {
    return;
  }
  // A command in a branch delay slot is excluded: the documented BIOS
  // workaround does not cover that case.
  if (!cpu->in_delay_slot && (sr & SR_CU2) != 0) {
    u32 const inst = bus_fetch32(bus, cpu->current_pc);
    if (!bus->fault && is_gte_command(inst)) {
      execute(cpu, bus, inst);
    }
  }
  take_exception(cpu, EXC_INT, 0);
}

static void branch_set(Cpu* cpu, u32 target, bool take) {
  cpu->delay_next = true;
  cpu->branch_taken = take;
  if (take) {
    cpu->next_pc = target;
  }
}

static u32 branch_target(Cpu* cpu, InstFields f) {
  return cpu->current_pc + INSTRUCTION_BYTES + (imm_se(f) << 2);
}

static u32 jump_target(Cpu* cpu, InstFields f) {
  return ((cpu->current_pc + INSTRUCTION_BYTES) & JUMP_PAGE_MASK) |
         (f.target << 2);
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
  ICACHE_TAG_VALID_MASK = 0xFu,
  ICACHE_TAG_ADDR_MASK = 0xFFFFF000u,
  ICACHE_TAG_MATCH = 0x10u,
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
  u32 const bcc = bus->cache_control;
  if ((bcc & BCC_IS1) == 0) {
    // IS1 clear addresses nothing, but a load still returns what an earlier
    // 0001E988h isolated store left in code-word storage.
    return cpu->icache_code[icache_code_index(addr)];
  }
  if ((bcc & BCC_TAG) != 0) {
    u32 const tag = cpu->icache_tag[icache_tag_index(addr)];
    u32 const valid = tag & ICACHE_TAG_VALID_MASK;
    u32 const match =
        (tag & ICACHE_TAG_ADDR_MASK) == (addr & ICACHE_TAG_ADDR_MASK)
            ? ICACHE_TAG_MATCH
            : 0u;
    return valid | match;
  }
  return cpu->icache_code[icache_code_index(addr)];
}

static void icache_write(Cpu* cpu, Bus const* bus, u32 addr, u32 value) {
  u32 const bcc = bus->cache_control;
  if ((bcc & BCC_IS1) == 0) {
    return;
  }
  if ((bcc & BCC_TAG) != 0) {
    cpu->icache_tag[icache_tag_index(addr)] =
        (value & ICACHE_TAG_VALID_MASK) | (addr & ICACHE_TAG_ADDR_MASK);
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

  if (cpu_in_isolated_mode(cpu)) {
    bus->fault = false;
    u32 word = icache_read(cpu, bus, addr);
    if constexpr (Width == 1) {
      word = (word >> ((addr & 3u) * 8u)) & 0xFFu;
    } else if constexpr (Width == 2) {
      word = (word >> ((addr & 2u) * 8u)) & 0xFFFFu;
    }
    if constexpr (Sign && Width == 1) {
      word = sign_extend_byte(word);
    } else if constexpr (Sign && Width == 2) {
      word = sign_extend_half(word);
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
    value = sign_extend_byte(value);
  } else if constexpr (Sign && Width == 2) {
    value = sign_extend_half(value);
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

  if (cpu_in_isolated_mode(cpu)) {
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
// addressed bytes with the register or memory value.
// ps1_docs/cpu/cpuspecifications.md
static u32 unaligned_shift(u32 addr) { return (addr & 3u) * 8u; }

static bool read_aligned_word(Cpu* cpu, Bus* bus, u32 addr, u32* word) {
  u32 const aligned = addr & ~3u;
  if (cpu_in_isolated_mode(cpu)) {
    bus->fault = false;
    *word = icache_read(cpu, bus, aligned);
    return true;
  }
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
  set_gpr(cpu, f.rd,
          get_gpr(cpu, f.rt) << (get_gpr(cpu, f.rs) & SHIFT_AMOUNT_MASK));
}

static void sp_srlv(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd,
          get_gpr(cpu, f.rt) >> (get_gpr(cpu, f.rs) & SHIFT_AMOUNT_MASK));
}

static void sp_srav(Cpu* cpu, Bus*, InstFields f) {
  u32 const shift = get_gpr(cpu, f.rs) & SHIFT_AMOUNT_MASK;
  set_gpr(cpu, f.rd, (u32)((s32)get_gpr(cpu, f.rt) >> shift));
}

static void sp_jr(Cpu* cpu, Bus*, InstFields f) {
  branch_set(cpu, get_gpr(cpu, f.rs), true);
}

static void sp_jalr(Cpu* cpu, Bus*, InstFields f) {
  u32 const target = get_gpr(cpu, f.rs);
  set_gpr(cpu, f.rd, cpu->current_pc + RETURN_ADDRESS_OFFSET);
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

static void set_muldiv_regs(Cpu* cpu, u32 lo, u32 hi) {
  cpu->lo = lo;
  cpu->hi = hi;
}

static void set_muldiv_product(Cpu* cpu, u64 product) {
  set_muldiv_regs(cpu, (u32)product, (u32)(product >> 32));
}

static void divide_signed(Cpu* cpu, u32 rs, u32 rt) {
  s32 const numerator = (s32)rs;
  s32 const denominator = (s32)rt;
  if (denominator == 0) {
    set_muldiv_regs(cpu, numerator < 0 ? 1u : 0xFFFFFFFFu, (u32)numerator);
  } else if (numerator == (s32)0x80000000 && denominator == -1) {
    set_muldiv_regs(cpu, 0x80000000u, 0u);
  } else {
    set_muldiv_regs(cpu, (u32)(numerator / denominator),
                    (u32)(numerator % denominator));
  }
}

static void divide_unsigned(Cpu* cpu, u32 numerator, u32 denominator) {
  if (denominator == 0) {
    set_muldiv_regs(cpu, 0xFFFFFFFFu, numerator);
  } else {
    set_muldiv_regs(cpu, numerator / denominator, numerator % denominator);
  }
}

static void store_signed_result(Cpu* cpu, u32 reg, s64 value) {
  if (value > 0x7FFFFFFFll || value < -0x80000000ll) {
    take_exception(cpu, EXC_OVF, 0);
    return;
  }
  set_gpr(cpu, reg, (u32)value);
}

static u32 mul_latency(u32 rs, bool is_signed) {
  u32 magnitude = rs;
  if (is_signed) {
    s32 const value = (s32)rs;
    magnitude = value < 0 ? (u32)(-(s64)value) : (u32)value;
  }
  if (magnitude <= MUL_SMALL_MAGNITUDE) {
    return MUL_LATENCY_SMALL;
  }
  if (magnitude <= MUL_MEDIUM_MAGNITUDE) {
    return MUL_LATENCY_MEDIUM;
  }
  return MUL_LATENCY_LARGE;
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
  set_muldiv_product(cpu, (u64)((s64)(s32)rs * (s64)(s32)rt));
  cpu->muldiv_ready = cpu->cycles_total + cpu->cycles + mul_latency(rs, true);
}

static void sp_multu(Cpu* cpu, Bus*, InstFields f) {
  u32 const rs = get_gpr(cpu, f.rs);
  u32 const rt = get_gpr(cpu, f.rt);
  set_muldiv_product(cpu, (u64)rs * (u64)rt);
  cpu->muldiv_ready = cpu->cycles_total + cpu->cycles + mul_latency(rs, false);
}

static void sp_div(Cpu* cpu, Bus*, InstFields f) {
  divide_signed(cpu, get_gpr(cpu, f.rs), get_gpr(cpu, f.rt));
  cpu->muldiv_ready = cpu->cycles_total + cpu->cycles + DIV_LATENCY;
}

static void sp_divu(Cpu* cpu, Bus*, InstFields f) {
  divide_unsigned(cpu, get_gpr(cpu, f.rs), get_gpr(cpu, f.rt));
  cpu->muldiv_ready = cpu->cycles_total + cpu->cycles + DIV_LATENCY;
}

static void sp_add(Cpu* cpu, Bus*, InstFields f) {
  store_signed_result(
      cpu, f.rd, (s64)(s32)get_gpr(cpu, f.rs) + (s64)(s32)get_gpr(cpu, f.rt));
}

static void sp_addu(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, f.rd, get_gpr(cpu, f.rs) + get_gpr(cpu, f.rt));
}

static void sp_sub(Cpu* cpu, Bus*, InstFields f) {
  store_signed_result(
      cpu, f.rd, (s64)(s32)get_gpr(cpu, f.rs) - (s64)(s32)get_gpr(cpu, f.rt));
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
  case SPECIAL_SLL:
    sp_sll(cpu, bus, f);
    break;
  case SPECIAL_SRL:
    sp_srl(cpu, bus, f);
    break;
  case SPECIAL_SRA:
    sp_sra(cpu, bus, f);
    break;
  case SPECIAL_SLLV:
    sp_sllv(cpu, bus, f);
    break;
  case SPECIAL_SRLV:
    sp_srlv(cpu, bus, f);
    break;
  case SPECIAL_SRAV:
    sp_srav(cpu, bus, f);
    break;
  case SPECIAL_JR:
    sp_jr(cpu, bus, f);
    break;
  case SPECIAL_JALR:
    sp_jalr(cpu, bus, f);
    break;
  case SPECIAL_SYSCALL:
    sp_syscall(cpu, bus, f);
    break;
  case SPECIAL_BREAK:
    sp_break(cpu, bus, f);
    break;
  case SPECIAL_MFHI:
    sp_mfhi(cpu, bus, f);
    break;
  case SPECIAL_MTHI:
    sp_mthi(cpu, bus, f);
    break;
  case SPECIAL_MFLO:
    sp_mflo(cpu, bus, f);
    break;
  case SPECIAL_MTLO:
    sp_mtlo(cpu, bus, f);
    break;
  case SPECIAL_MULT:
    sp_mult(cpu, bus, f);
    break;
  case SPECIAL_MULTU:
    sp_multu(cpu, bus, f);
    break;
  case SPECIAL_DIV:
    sp_div(cpu, bus, f);
    break;
  case SPECIAL_DIVU:
    sp_divu(cpu, bus, f);
    break;
  case SPECIAL_ADD:
    sp_add(cpu, bus, f);
    break;
  case SPECIAL_ADDU:
    sp_addu(cpu, bus, f);
    break;
  case SPECIAL_SUB:
    sp_sub(cpu, bus, f);
    break;
  case SPECIAL_SUBU:
    sp_subu(cpu, bus, f);
    break;
  case SPECIAL_AND:
    sp_and(cpu, bus, f);
    break;
  case SPECIAL_OR:
    sp_or(cpu, bus, f);
    break;
  case SPECIAL_XOR:
    sp_xor(cpu, bus, f);
    break;
  case SPECIAL_NOR:
    sp_nor(cpu, bus, f);
    break;
  case SPECIAL_SLT:
    sp_slt(cpu, bus, f);
    break;
  case SPECIAL_SLTU:
    sp_sltu(cpu, bus, f);
    break;
  default:
    op_illegal(cpu, bus, f);
    break;
  }
}

// Branches and jumps

static void op_j(Cpu* cpu, Bus*, InstFields f) {
  branch_set(cpu, jump_target(cpu, f), true);
}

static void op_jal(Cpu* cpu, Bus*, InstFields f) {
  set_gpr(cpu, 31, cpu->current_pc + RETURN_ADDRESS_OFFSET);
  branch_set(cpu, jump_target(cpu, f), true);
}

static void op_beq(Cpu* cpu, Bus*, InstFields f) {
  bool const take = get_gpr(cpu, f.rs) == get_gpr(cpu, f.rt);
  branch_set(cpu, branch_target(cpu, f), take);
}

static void op_bne(Cpu* cpu, Bus*, InstFields f) {
  bool const take = get_gpr(cpu, f.rs) != get_gpr(cpu, f.rt);
  branch_set(cpu, branch_target(cpu, f), take);
}

static bool regimm_taken(u32 rs_value, u32 rt) {
  bool const branch_if_nonnegative = (rt & REGIMM_BGEZ_BIT) != 0;
  return ((s32)rs_value < 0) ^ branch_if_nonnegative;
}

static bool regimm_links(u32 rt) {
  return (rt & REGIMM_LINK_MASK) == REGIMM_LINK_VALUE;
}

// Every opcode 01h encoding is a conditional branch on the PS1. `rt` bit 0
// selects the condition (0: branch when rs < 0, 1: branch when rs >= 0) and
// bits 1-4 select the link form when they encode 10h. The link is written even
// when the branch is not taken, and the condition uses rs from before the link.
// ps1_docs/cpu/cpuspecifications.md
static void op_regimm(Cpu* cpu, Bus*, InstFields f) {
  u32 const rs_value = get_gpr(cpu, f.rs);
  bool const take = regimm_taken(rs_value, f.rt);
  if (regimm_links(f.rt)) {
    set_gpr(cpu, 31, cpu->current_pc + RETURN_ADDRESS_OFFSET);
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
  store_signed_result(cpu, f.rt,
                      (s64)(s32)get_gpr(cpu, f.rs) + (s64)(s32)(s16)f.imm);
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

template <u32 Width, bool Sign>
static void op_load_imm(Cpu* cpu, Bus* bus, InstFields f) {
  u32 const addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 value = 0;
  if (load_bus<Width, Sign>(cpu, bus, addr, &value)) {
    queue_load(cpu, f.rt, value);
  }
}

static void op_lwl(Cpu* cpu, Bus* bus, InstFields f) {
  u32 const addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 word = 0;
  if (!read_aligned_word(cpu, bus, addr, &word)) {
    return;
  }
  u32 const value =
      merge_lwl(load_merge_base(cpu, f.rt), word, unaligned_shift(addr));
  queue_load(cpu, f.rt, value);
}

static void op_lwr(Cpu* cpu, Bus* bus, InstFields f) {
  u32 const addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 word = 0;
  if (!read_aligned_word(cpu, bus, addr, &word)) {
    return;
  }
  u32 const value =
      merge_lwr(load_merge_base(cpu, f.rt), word, unaligned_shift(addr));
  queue_load(cpu, f.rt, value);
}

// Stores

template <u32 Width>
static void op_store_imm(Cpu* cpu, Bus* bus, InstFields f) {
  u32 const addr = get_gpr(cpu, f.rs) + imm_se(f);
  store_bus<Width>(cpu, bus, addr, get_gpr(cpu, f.rt));
}

static void op_swl(Cpu* cpu, Bus* bus, InstFields f) {
  u32 const addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 word = 0;
  if (!read_aligned_word(cpu, bus, addr, &word)) {
    return;
  }
  u32 const new_word =
      merge_swl(word, get_gpr(cpu, f.rt), unaligned_shift(addr));
  store_bus<4>(cpu, bus, addr & ~3u, new_word);
}

static void op_swr(Cpu* cpu, Bus* bus, InstFields f) {
  u32 const addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 word = 0;
  if (!read_aligned_word(cpu, bus, addr, &word)) {
    return;
  }
  u32 const new_word =
      merge_swr(word, get_gpr(cpu, f.rt), unaligned_shift(addr));
  store_bus<4>(cpu, bus, addr & ~3u, new_word);
}

// Coprocessors

static bool cop_enabled(Cpu* cpu, u32 index) {
  u32 const bit = SR_CU0 << index;
  return (cpu->cop0[COP0_SR] & bit) != 0;
}

static bool cop_usable(Cpu* cpu, u32 index) {
  if (cop_enabled(cpu, index)) {
    return true;
  }
  take_exception(cpu, EXC_CPU, 0, index);
  return false;
}

static void op_cop0(Cpu* cpu, Bus*, InstFields f) {
  switch (f.rs) {
  case COP0_RS_MFC0:
    // PRID is a read-only constant, not storage.
    set_gpr(cpu, f.rt, f.rd == COP0_PRID ? CPU_PRID_VALUE : cpu->cop0[f.rd]);
    break;
  case COP0_RS_MTC0:
    if (f.rd == COP0_CAUSE) {
      // Only the software interrupt lines are writable; the pending
      // field is driven by the devices. ps1_docs/cpu/cpuspecifications.md
      u32 const cause = cpu->cop0[COP0_CAUSE];
      u32 const sw_ip_mask = CAUSE_IP0 | CAUSE_IP1;
      cpu->cop0[COP0_CAUSE] =
          (cause & ~sw_ip_mask) | (get_gpr(cpu, f.rt) & sw_ip_mask);
      refresh_irq_pending(cpu);
    } else if (f.rd != COP0_PRID) {
      cpu->cop0[f.rd] = get_gpr(cpu, f.rt);
      if (f.rd == COP0_SR) {
        refresh_irq_pending(cpu);
      }
    }
    break;
  case COP0_RS_BC0: {
    // BC0F always branches; BC0T never does.
    // ps1_docs/cpu/cpuspecifications.md, COP0 Misc
    if (!cop_usable(cpu, 0)) {
      break;
    }
    branch_set(cpu, branch_target(cpu, f), (f.rt & 1u) == 0);
    break;
  }
  case COP0_RS_RFE:
    if (f.funct == COP0_FUNCT_RFE) {
      u32 const sr = cpu->cop0[COP0_SR];
      cpu->cop0[COP0_SR] = (sr & ~SR_MODE_STACK_MASK) |
                           ((sr >> SR_MODE_SHIFT) & SR_MODE_STACK_MASK);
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
  if (!cop_usable(cpu, 1)) {
    return;
  }
  if (f.rs == COP_RS_MFC) {
    set_gpr(cpu, f.rt, 0);
  }
}

static void op_cop2(Cpu* cpu, Bus*, InstFields f) {
  if (!cop_usable(cpu, 2)) {
    return;
  }

  switch (f.rs) {
  case COP2_RS_MFC2:
    queue_load(cpu, f.rt, gte_read_data(&cpu->gte, f.rd));
    break;
  case COP2_RS_CFC2:
    queue_load(cpu, f.rt, gte_read_control(&cpu->gte, f.rd + 32));
    break;
  case COP2_RS_MTC2:
    gte_write_data(&cpu->gte, f.rd, get_gpr(cpu, f.rt));
    break;
  case COP2_RS_CTC2:
    gte_write_control(&cpu->gte, f.rd + 32, get_gpr(cpu, f.rt));
    break;
  case COP2_RS_BC2: {
    // No coprocessor drives the condition input, so BC2F always branches
    // and BC2T never does. ps1_docs/cpu/cpuspecifications.md
    bool const take = (f.rt & 1u) == 0;
    branch_set(cpu, branch_target(cpu, f), take);
    break;
  }
  default:
    if (f.rs >= COP2_RS_COMMAND_BASE) {
      u32 const command = ((f.rs & 0xFu) << INST_RS_SHIFT) |
                          (f.rt << INST_RT_SHIFT) | (f.rd << INST_RD_SHIFT) |
                          (f.sa << INST_SA_SHIFT) | f.funct;
      gte_execute(&cpu->gte, command);
      cpu->cycles += gte_command_cycles(command);
    }
    break;
  }
}

static void op_cop3(Cpu* cpu, Bus*, InstFields f) {
  if (!cop_usable(cpu, 3)) {
    return;
  }
  if (f.rs == COP_RS_MFC) {
    set_gpr(cpu, f.rt, 0);
  }
}

static void op_lwc(Cpu* cpu, Bus*, InstFields, u32 index) {
  // The conformance ROM expects a no-op when the coprocessor is enabled
  // (testSwc0Enabled); the ps1_docs line requiring an unconditional CpU
  // conflicts with that and is recorded in design.md.
  (void)cop_usable(cpu, index);
}

static void op_swc(Cpu* cpu, Bus*, InstFields, u32 index) {
  (void)cop_usable(cpu, index);
}

static void op_lwc0(Cpu* c, Bus* b, InstFields f) { op_lwc(c, b, f, 0); }
static void op_lwc1(Cpu* c, Bus* b, InstFields f) { op_lwc(c, b, f, 1); }
static void op_lwc3(Cpu* c, Bus* b, InstFields f) { op_lwc(c, b, f, 3); }
static void op_swc0(Cpu* c, Bus* b, InstFields f) { op_swc(c, b, f, 0); }
static void op_swc1(Cpu* c, Bus* b, InstFields f) { op_swc(c, b, f, 1); }
static void op_swc3(Cpu* c, Bus* b, InstFields f) { op_swc(c, b, f, 3); }

static void op_lwc2(Cpu* cpu, Bus* bus, InstFields f) {
  if (!cop_usable(cpu, 2)) {
    return;
  }

  u32 const addr = get_gpr(cpu, f.rs) + imm_se(f);
  u32 value = 0;
  if (load_bus<4, false>(cpu, bus, addr, &value)) {
    gte_write_data(&cpu->gte, f.rt, value);
  }
}

static void op_swc2(Cpu* cpu, Bus* bus, InstFields f) {
  if (!cop_usable(cpu, 2)) {
    return;
  }

  u32 const addr = get_gpr(cpu, f.rs) + imm_se(f);
  store_bus<4>(cpu, bus, addr, gte_read_data(&cpu->gte, f.rt));
}

static void execute(Cpu* cpu, Bus* bus, u32 inst) {
  InstFields const f = decode_fields(inst);
  switch (inst >> 26) {
  case OP_SPECIAL:
    op_special(cpu, bus, f);
    break;
  case OP_REGIMM:
    op_regimm(cpu, bus, f);
    break;
  case OP_J:
    op_j(cpu, bus, f);
    break;
  case OP_JAL:
    op_jal(cpu, bus, f);
    break;
  case OP_BEQ:
    op_beq(cpu, bus, f);
    break;
  case OP_BNE:
    op_bne(cpu, bus, f);
    break;
  case OP_BLEZ:
    op_blez(cpu, bus, f);
    break;
  case OP_BGTZ:
    op_bgtz(cpu, bus, f);
    break;
  case OP_ADDI:
    op_addi(cpu, bus, f);
    break;
  case OP_ADDIU:
    op_addiu(cpu, bus, f);
    break;
  case OP_SLTI:
    op_slti(cpu, bus, f);
    break;
  case OP_SLTIU:
    op_sltiu(cpu, bus, f);
    break;
  case OP_ANDI:
    op_andi(cpu, bus, f);
    break;
  case OP_ORI:
    op_ori(cpu, bus, f);
    break;
  case OP_XORI:
    op_xori(cpu, bus, f);
    break;
  case OP_LUI:
    op_lui(cpu, bus, f);
    break;
  case OP_COP0:
    op_cop0(cpu, bus, f);
    break;
  case OP_COP1:
    op_cop1(cpu, bus, f);
    break;
  case OP_COP2:
    op_cop2(cpu, bus, f);
    break;
  case OP_COP3:
    op_cop3(cpu, bus, f);
    break;
  case OP_LB:
    op_load_imm<1, true>(cpu, bus, f);
    break;
  case OP_LH:
    op_load_imm<2, true>(cpu, bus, f);
    break;
  case OP_LWL:
    op_lwl(cpu, bus, f);
    break;
  case OP_LW:
    op_load_imm<4, false>(cpu, bus, f);
    break;
  case OP_LBU:
    op_load_imm<1, false>(cpu, bus, f);
    break;
  case OP_LHU:
    op_load_imm<2, false>(cpu, bus, f);
    break;
  case OP_LWR:
    op_lwr(cpu, bus, f);
    break;
  case OP_SB:
    op_store_imm<1>(cpu, bus, f);
    break;
  case OP_SH:
    op_store_imm<2>(cpu, bus, f);
    break;
  case OP_SWL:
    op_swl(cpu, bus, f);
    break;
  case OP_SW:
    op_store_imm<4>(cpu, bus, f);
    break;
  case OP_SWR:
    op_swr(cpu, bus, f);
    break;
  case OP_LWC0:
    op_lwc0(cpu, bus, f);
    break;
  case OP_LWC1:
    op_lwc1(cpu, bus, f);
    break;
  case OP_LWC2:
    op_lwc2(cpu, bus, f);
    break;
  case OP_LWC3:
    op_lwc3(cpu, bus, f);
    break;
  case OP_SWC0:
    op_swc0(cpu, bus, f);
    break;
  case OP_SWC1:
    op_swc1(cpu, bus, f);
    break;
  case OP_SWC2:
    op_swc2(cpu, bus, f);
    break;
  case OP_SWC3:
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
  cpu->next_pc = (u32)CPU_RESET_PC + INSTRUCTION_BYTES;
  cpu->current_pc = CPU_RESET_PC;
}

static u32 cpu_finish_step(Cpu* cpu) {
  u32 const cycles = minimum_cycles(cpu->cycles);
  cpu->cycles_total += cycles;
  return cycles;
}

// Common per-instruction state transition for the single-step paths. Returns
// the previous pending load so the caller can commit it after execution.
static PendingLoad begin_cpu_instruction(Cpu* cpu) {
  PendingLoad const previous = cpu->pending_load;
  cpu->pending_load.valid = false;
  cpu->previous_load = previous;
  cpu->pc = cpu->next_pc;
  cpu->next_pc = cpu->pc + INSTRUCTION_BYTES;
  cpu->written_mask = 0;
  return previous;
}

static void commit_previous_load(Cpu* cpu, PendingLoad const& previous) {
  // A write to the register during this instruction cancels the pending load,
  // so the delay-slot value never becomes visible.
  // ps1_docs/cpu/cpuspecifications.md
  if (!cpu->exception_taken && previous.valid &&
      (cpu->written_mask & (1u << previous.reg)) == 0) {
    set_gpr(cpu, previous.reg, previous.value);
  }
  cpu->previous_load.valid = false;
}

u32 cpu_step(Cpu* cpu, Bus* bus) {
  DCHECK(cpu);
  DCHECK(bus);

  u32 const fetch_pc = cpu->pc;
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
      cpu->cycles = MIN_INSTRUCTION_CYCLES;
    } else {
      cpu->cycles = page_fetch_cycles(bus->page_cycles[fetch_page_index]);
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

  PendingLoad const previous = begin_cpu_instruction(cpu);
  execute(cpu, bus, inst);
  commit_previous_load(cpu, previous);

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
  u32 const width = size_sign & JIT_ACCESS_SIZE_MASK;
  bool const sign = (size_sign & JIT_ACCESS_SIGN_BIT) != 0;
  u32 value = 0;
  if (!load_mem(cpu, bus, addr, width, sign, &value)) {
    return 0;
  }
  return value;
}

bool cpu_jit_store(Cpu* cpu, Bus* bus, u32 addr, u32 size_sign, u32 value) {
  DCHECK(cpu);
  DCHECK(bus);
  return store_mem(cpu, bus, addr, size_sign & JIT_ACCESS_SIZE_MASK, value);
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
  case MULDIV_KIND_MULT:
    set_muldiv_product(cpu, (u64)((s64)(s32)rs * (s64)(s32)rt));
    cpu->muldiv_ready = cpu->cycles_total + mul_latency(rs, true);
    break;
  case MULDIV_KIND_MULTU:
    set_muldiv_product(cpu, (u64)rs * (u64)rt);
    cpu->muldiv_ready = cpu->cycles_total + mul_latency(rs, false);
    break;
  case MULDIV_KIND_DIV:
    divide_signed(cpu, rs, rt);
    cpu->muldiv_ready = cpu->cycles_total + DIV_LATENCY;
    break;
  case MULDIV_KIND_DIVU:
    divide_unsigned(cpu, rs, rt);
    cpu->muldiv_ready = cpu->cycles_total + DIV_LATENCY;
    break;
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

static SLOP_FORCEINLINE PendingLoad block_state_begin_op(BlockState* state) {
  state->delay_next = false;
  PendingLoad const previous = state->pending_load;
  state->pending_load.valid = false;
  state->previous_load = previous;
  state->pc = state->next_pc;
  state->next_pc = state->pc + INSTRUCTION_BYTES;
  state->written_mask = 0;
  return previous;
}

static SLOP_FORCEINLINE void
block_complete_pending_load(Cpu* cpu, BlockState* state, CachedOp const* op) {
  if (!state->pending_load.valid) {
    return;
  }
  if (op->load_mode == BLOCK_LOAD_IMMEDIATE) {
    state_set_gpr(cpu, state, state->pending_load.reg,
                  state->pending_load.value);
    state->pending_load.valid = false;
  } else if (op->load_mode == BLOCK_LOAD_CANCEL) {
    state->pending_load.valid = false;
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
                  get_gpr(cpu, op->rt)
                      << (get_gpr(cpu, op->rs) & SHIFT_AMOUNT_MASK));
    break;
  case BlockOp::Srlv:
    state_set_gpr(cpu, state, op->rd,
                  get_gpr(cpu, op->rt) >>
                      (get_gpr(cpu, op->rs) & SHIFT_AMOUNT_MASK));
    break;
  case BlockOp::Srav:
    state_set_gpr(cpu, state, op->rd,
                  (u32)((s32)get_gpr(cpu, op->rt) >>
                        (get_gpr(cpu, op->rs) & SHIFT_AMOUNT_MASK)));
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
    u32 const target = get_gpr(cpu, op->rs);
    state_set_gpr(cpu, state, op->rd, pc + RETURN_ADDRESS_OFFSET);
    state_branch(state, target, true);
    break;
  }
  case BlockOp::J:
    state_branch(state, op->aux, true);
    break;
  case BlockOp::Jal:
    state_set_gpr(cpu, state, 31, pc + RETURN_ADDRESS_OFFSET);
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
    u32 const rs_value = get_gpr(cpu, op->rs);
    if (regimm_links(op->rt)) {
      state_set_gpr(cpu, state, 31, pc + RETURN_ADDRESS_OFFSET);
    }
    state_branch(state, op->aux, regimm_taken(rs_value, op->rt));
    break;
  }
  default:
    return false;
  }
  return true;
}

static void complete_cpu_pending_load(Cpu* cpu, CachedOp const* op) {
  if (!cpu->pending_load.valid) {
    return;
  }
  if (op->load_mode == BLOCK_LOAD_IMMEDIATE) {
    set_gpr(cpu, cpu->pending_load.reg, cpu->pending_load.value);
    cpu->pending_load.valid = false;
  } else if (op->load_mode == BLOCK_LOAD_CANCEL) {
    cpu->pending_load.valid = false;
  }
}

// One op's architectural bookkeeping, shared by the block interpreter and the
// phase-1 JIT backend. Returns Continue when the op completed, Immediate when
// the scheduler must service a device boundary, or Exception when an exception
// was raised.
static JitStepResult step_cached_op(Cpu* cpu, Bus* bus,
                                    CachedBlock const* block, u32 index) {
  CachedOp const* op = &block->ops[index];
  cpu->current_pc = block->pc + INSTRUCTION_BYTES * index;
  cpu->exception_taken = false;
  cpu->in_delay_slot = cpu->delay_next;
  cpu->delay_next = false;
  cpu->cycles = op->fetch_cycles;

  PendingLoad const previous = begin_cpu_instruction(cpu);
  execute(cpu, bus, block->words[index]);
  commit_previous_load(cpu, previous);
  complete_cpu_pending_load(cpu, op);
  (void)cpu_finish_step(cpu);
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

struct MemAccessShape {
  u32 width;
  bool sign;
  bool store;
};

static bool block_mem_access_shape(BlockOp id, MemAccessShape* shape) {
  switch (id) {
  case BlockOp::Lb:
    *shape = {1, true, false};
    return true;
  case BlockOp::Lbu:
    *shape = {1, false, false};
    return true;
  case BlockOp::Lh:
    *shape = {2, true, false};
    return true;
  case BlockOp::Lhu:
    *shape = {2, false, false};
    return true;
  case BlockOp::Lw:
    *shape = {4, false, false};
    return true;
  case BlockOp::Sb:
    *shape = {1, false, true};
    return true;
  case BlockOp::Sh:
    *shape = {2, false, true};
    return true;
  case BlockOp::Sw:
    *shape = {4, false, true};
    return true;
  default:
    return false;
  }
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
  if (cpu_in_isolated_mode(cpu)) {
    return false;
  }

  MemAccessShape shape = {};
  if (!block_mem_access_shape((BlockOp)op->id, &shape)) {
    return false;
  }

  u32 const addr = get_gpr(cpu, op->rs) + op->aux;
  if (shape.width > 1 && (addr & (shape.width - 1u)) != 0) {
    return false;
  }
  u32 const page_index = addr >> BUS_PAGE_SHIFT;
  u8* page =
      shape.store ? bus->write_page[page_index] : bus->read_page[page_index];
  if (page == nullptr) {
    return false;
  }

  u32 load_data_cycles = 0;
  if (!shape.store) {
    load_data_cycles = page_fetch_cycles(bus->page_cycles[page_index]) - 1u;
  }

  PendingLoad const previous = block_state_begin_op(state);

  bus->fault = false;
  u8* ptr = page + (addr & BUS_PAGE_MASK);
  if (shape.store) {
    u32 const value = get_gpr(cpu, op->rt);
    if (shape.width == 1) {
      ptr[0] = (u8)value;
    } else if (shape.width == 2) {
      u16 const half = (u16)value;
      mem_copy(ptr, &half, (iz)sizeof(half));
    } else {
      mem_copy(ptr, &value, (iz)sizeof(value));
    }
  } else {
    u32 value;
    if (shape.width == 1) {
      value = ptr[0];
    } else if (shape.width == 2) {
      u16 half;
      mem_copy(&half, ptr, (iz)sizeof(half));
      value = half;
    } else {
      mem_copy(&value, ptr, (iz)sizeof(value));
    }
    if (shape.sign) {
      value =
          shape.width == 1 ? sign_extend_byte(value) : sign_extend_half(value);
    }
    u32 const reg = op->rt;
    state->pending_load.reg = reg;
    state->pending_load.value = value;
    state->pending_load.valid = true;
    state->written_mask |= 1u << reg;
  }

  block_finish_local(cpu, state, previous);
  block_complete_pending_load(cpu, state, op);

  u32 const cycles = op_fetch_cycles(op) + load_data_cycles;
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
      PendingLoad const previous = block_state_begin_op(state);
      block_execute_local(cpu, op, state, block->pc + INSTRUCTION_BYTES * i);
      block_finish_local(cpu, state, previous);
      state->cycles_total += op_fetch_cycles(op);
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
        u32 const target = block->ops[i - 1].aux;
        state->pc = target;
        state->next_pc = target + INSTRUCTION_BYTES;
        state->current_pc = block->pc + INSTRUCTION_BYTES * i;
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
    state->current_pc = block->pc + INSTRUCTION_BYTES * (u32)(block->count - 1);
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

u32 cpu_run_block(Cpu* cpu, Bus* bus, CachedBlock const* block) {
  u64 const start = cpu->cycles_total;
  BlockState state;
  block_state_load(&state, cpu);
  block_run_ops_dispatch(cpu, bus, block, &state);

  // The delay-slot bit describes the instruction just executed, not the next
  // fetch. A block always includes its branch's slot, so the next fetch is a
  // normal instruction and must not be forced onto the single-step path.
  block_state_store(cpu, &state);
  cpu->in_delay_slot = false;
  return (u32)(cpu->cycles_total - start);
}

static void stats_record(ExecutionStats* stats, u64* tier_ticks,
                         u64* tier_cycles, u64 start_ticks, u64 start_cycles,
                         Cpu* cpu, Bus* bus, u32 pc) {
  u64 const cycles = cpu->cycles_total - start_cycles;
  *tier_ticks += stats->now_ticks() - start_ticks;
  *tier_cycles += cycles;
  if (bus_fetch_is_ram(bus, pc)) {
    stats->ram_cycles += cycles;
  } else if (bus_fetch_is_bios(bus, pc)) {
    stats->bios_cycles += cycles;
  } else {
    u32 const paddr = pc & PHYSICAL_ADDRESS_MASK;
    if (paddr < BUS_LOW_RAM_SIZE) {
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
  u32 const pc = cpu->pc;
  u64 const start_ticks = stats->now_ticks();
  u64 const start_cycles = cpu->cycles_total;
  cpu_step(cpu, bus);
  stats_record(stats, &stats->precise_ticks, &stats->precise_cycles,
               start_ticks, start_cycles, cpu, bus, pc);
}

static bool chain_block_matches(CachedBlock const* block, u32 pc, u32 code_gen,
                                u32 map_gen, bool trace) {
  return block != nullptr && block->pc == pc && block->generation == code_gen &&
         block->map_generation == map_gen && block->count != 0 &&
         ((block->flags & BLOCK_FLAG_TRACE) != 0) == trace &&
         (block->flags & BLOCK_FLAG_LOW_RAM) == 0;
}

static CachedBlock* predict_chain_block(CachedBlock* previous, u32 pc,
                                        u32 code_gen, u32 map_gen, bool trace) {
  if (previous == nullptr) {
    return nullptr;
  }
  CachedBlock* const predicted = previous->chain_block;
  return chain_block_matches(predicted, pc, code_gen, map_gen, trace)
             ? predicted
             : nullptr;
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
  (void)cpu_finish_step(cpu);
  return true;
}

// True when the next fetch cannot enter a cached block and must take the
// exact single-step path: a delay slot, non-linear successor, isolated-mode
// fetch, or non-cacheable address.
static bool fetch_needs_single_step(Cpu const* cpu, Bus const* bus, u32 pc,
                                    bool in_delay_slot, u32 next_pc) {
  if (in_delay_slot || next_pc != pc + INSTRUCTION_BYTES) {
    return true;
  }
  if (cpu_in_isolated_mode(cpu)) {
    return true;
  }
  return !bus_fetch_is_cacheable(bus, pc);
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
      bool const single_step = fetch_needs_single_step(
          cpu, bus, pc, state_live ? state.in_delay_slot : cpu->in_delay_slot,
          state_live ? state.next_pc : cpu->next_pc);
      if (!single_step) {
        block = code_cache_lookup(cache, bus, pc, watch.pc, watch.count);
      }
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

static ExecutionStats* active_stats(CodeCache* cache) {
  ExecutionStats* stats = cache->stats;
  if (stats != nullptr && stats->now_ticks == nullptr) {
    return nullptr;
  }
  return stats;
}

static void stats_add_scheduler(ExecutionStats* stats, u64 start_ticks) {
  u64 const elapsed = stats->now_ticks() - start_ticks;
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

// Removes one entry from the compact compiled-block list and marks the block
// unlinked. `position` is the index of the block to remove.
static void unlink_compiled_block(CodeCache* cache, u32 position) {
  CachedBlock* block = &cache->blocks[cache->compiled_blocks[position]];
  u32 const last = cache->compiled_count - 1u;
  u16 const last_block = cache->compiled_blocks[last];
  cache->compiled_count = last;
  if (position != last) {
    cache->compiled_blocks[position] = last_block;
    cache->blocks[last_block].compiled_index = (u16)position;
  }
  block->compiled_index = BLOCK_NO_INDEX;
}

// Reconciles compiled code with the current guest generations. Runs only at a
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
      bool const words_match =
          block->jit_entry != nullptr &&
          block->map_generation == bus->map_generation &&
          code_cache_words_match(block, bus);
      if (words_match &&
          !code_cache_refresh_fetch_cycles(bus, block)) {
        position++;
        continue;
      }
      if (can_retire && block->jit_span_rx != nullptr) {
        cache->jit->retire(cache->jit->ctx, block->jit_span_rx);
      }
      block_clear_jit_state(block);
      unlink_compiled_block(cache, position);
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

  ExecutionStats* const stats = active_stats(cache);
  u64 const start_ticks = stats ? stats->now_ticks() : 0;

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
    stats_add_scheduler(stats, start_ticks);
  }
}

void cpu_run_session_end(Cpu* cpu, Bus* bus, CodeCache* cache) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(cache);
  (void)cpu;
  (void)bus;

  ExecutionStats* const stats = active_stats(cache);
  u64 const start_ticks = stats ? stats->now_ticks() : 0;
  if (cache->jit != nullptr && cache->jit->bind != nullptr &&
      cache->jit->unbind != nullptr) {
    cache->jit->unbind(cache->jit->ctx);
  }
  if (stats != nullptr) {
    stats_add_scheduler(stats, start_ticks);
  }
}

CpuRunStop cpu_run_prepared(Cpu* cpu, Bus* bus, CodeCache* cache, u64 deadline,
                            CpuWatch watch) {
  DCHECK(cpu);
  DCHECK(bus);
  DCHECK(cache);

  ExecutionStats* const stats = active_stats(cache);
  u64 const stats_start_ticks = stats ? stats->now_ticks() : 0;
  u64 const stats_tiers_before =
      stats ? stats->jit_ticks + stats->block_ticks + stats->precise_ticks : 0;
  DEFER({
    if (stats != nullptr) {
      u64 const total = stats->now_ticks() - stats_start_ticks;
      stats->total_ticks += total;
      u64 const attributed = stats->jit_ticks + stats->block_ticks +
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

    CachedBlock* block = nullptr;
    if (cache->enabled &&
        !fetch_needs_single_step(cpu, bus, cpu->pc, cpu->in_delay_slot,
                                 cpu->next_pc)) {
      if (chain_blocks) {
        block = predict_chain_block(previous, cpu->pc, bus->code_generation,
                                    bus->map_generation, cache->trace);
      }
      if (block == nullptr) {
        block = code_cache_lookup(cache, bus, cpu->pc, watch.pc, watch.count);
      }
    }
    if (block == nullptr) {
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
      using JitEntry = u32 (*)(Cpu*, Bus*, CodeCache*, u64);
      JitEntry const entry = (JitEntry)block->jit_entry;
      if (stats == nullptr) {
        entry(cpu, bus, cache, deadline);
      } else {
        u64 const start_ticks = stats->now_ticks();
        u64 const start_cycles = cpu->cycles_total;
        entry(cpu, bus, cache, deadline);
        stats_record(stats, &stats->jit_ticks, &stats->jit_cycles, start_ticks,
                     start_cycles, cpu, bus, block->pc);
      }
    } else if (stats == nullptr) {
      cpu_run_block(cpu, bus, block);
    } else {
      u64 const start_ticks = stats->now_ticks();
      u64 const start_cycles = cpu->cycles_total;
      cpu_run_block(cpu, bus, block);
      stats_record(stats, &stats->block_ticks, &stats->block_cycles,
                   start_ticks, start_cycles, cpu, bus, block->pc);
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
