#include "block_cache.h"

#include "bus.h"
#include "cpu.h"

enum : u32 {
  BLOCK_INSTRUCTION_BYTES = INST_BYTES,
  BLOCK_WORD_SHIFT = 2u,
  BLOCK_PC_SEGMENT_SHIFT = 29,
  BLOCK_PC_JUMP_MASK = 0xF0000000u,
  BLOCK_NO_REGISTER = 32,
  BLOCK_MAX_TRACE_SIDE_EXITS = 4,
  BLOCK_INSTRUCTION_NOP = 0u,
  COP2_COMMAND_MASK = 0x01FFFFFFu,
  RAM_CODE_BYTE_BITS = 8,
  RAM_CODE_BYTE_SHIFT = 3,
  RAM_CODE_WORD_MASK = RAM_CODE_BYTE_BITS - 1,
  RAM_CODE_BYTES = BUS_RAM_SIZE /
      (BLOCK_INSTRUCTION_BYTES * RAM_CODE_BYTE_BITS),
};

static bool watch_contains(u32 const* watch_pc, iz watch_count, u32 addr) {
  for (iz i = 0; i < watch_count; i++) {
    if (watch_pc[i] == addr) {
      return true;
    }
  }
  return false;
}

static void set_writes(CachedOp* op, u32 reg) { op->writes_reg = (u8)reg; }

static void set_rd_op(CachedOp* op, BlockOp id, u32 flags = 0) {
  op->id = id;
  op->flags |= flags;
  set_writes(op, op->rd);
}

static void set_rt_op(CachedOp* op, BlockOp id, u32 aux, u32 flags = 0) {
  op->id = id;
  op->aux = aux;
  op->flags |= flags;
  set_writes(op, op->rt);
}

static void set_imm_op(CachedOp* op, BlockOp id, u32 aux, u32 flags = 0) {
  op->id = id;
  op->aux = aux;
  op->flags |= flags;
}

static u32 branch_target(u32 pc, InstFields const& f) {
  return pc + BLOCK_INSTRUCTION_BYTES + (imm_se(f) << 2);
}

static u32 jump_target(u32 pc, InstFields const& f) {
  return ((pc + BLOCK_INSTRUCTION_BYTES) & BLOCK_PC_JUMP_MASK) |
         (f.target << 2);
}

static bool cop0_writes_sr(u32 rs, u32 rd, u32 funct) {
  return (rs == COP0_RS_MTC0 && rd == COP0_SR) ||
         (rs == COP0_RS_CO && funct == COP0_FUNCT_RFE);
}

static void decode_coprocessor(CachedOp* op, BlockOp id, InstFields const& f) {
  op->id = id;
  if (f.rs == 0) {
    set_writes(op, f.rt);
  }
}

static bool gte_reads_reg(u32 rs) {
  return rs == COP2_RS_MFC2 || rs == COP2_RS_CFC2;
}

static bool is_conditional_branch(BlockOp id) {
  return id == BlockOp::Beq || id == BlockOp::Bne || id == BlockOp::Blez ||
         id == BlockOp::Bgtz;
}

// Trace blocks follow the fall-through of a conditional branch whose delay
// slot is a nop; the branch's taken path becomes a side exit. The builder and
// the JIT op decoder reconstruct the same policy from this predicate.
static bool trace_side_exit_eligible(bool trace, CachedOp const* branch,
                                     u32 branch_pc, u32 slot_inst,
                                     u32 slot_index, u32 side_exit_count) {
  return trace && slot_inst == BLOCK_INSTRUCTION_NOP &&
         slot_index + 1 < BLOCK_MAX_OPS &&
         side_exit_count < BLOCK_MAX_TRACE_SIDE_EXITS &&
         is_conditional_branch((BlockOp)branch->id) &&
         branch->aux != branch_pc + 2 * BLOCK_INSTRUCTION_BYTES;
}

static bool op_writes_sr(CachedOp const* op) {
  if ((BlockOp)op->id != BlockOp::Cop0) {
    return false;
  }
  return cop0_writes_sr(op->rs, op->rd, op->funct);
}

static u32 chunk_slot_index(u32 pc) {
  return (pc & (BLOCK_CHUNK_SIZE - 1u)) >> BLOCK_WORD_SHIFT;
}

static u32 ram_code_word_index(u32 address) {
  return (address & (BUS_RAM_SIZE - 1u)) >> BLOCK_WORD_SHIFT;
}

static u32 ram_code_byte_index(u32 word) { return word >> RAM_CODE_BYTE_SHIFT; }

static u8 ram_code_bit_mask(u32 word) {
  return (u8)(1u << (word & RAM_CODE_WORD_MASK));
}

static bool ram_code_bit_set(CodeCache const* cache, u32 word) {
  return (cache->ram_code_bits[ram_code_byte_index(word)] &
          ram_code_bit_mask(word)) != 0;
}

static u16 block_index(CodeCache const* cache, CachedBlock const* block) {
  return (u16)(block - cache->blocks);
}

static bool block_chunk_index(u32 pc, u32* out) {
  u32 const segment = pc >> BLOCK_PC_SEGMENT_SHIFT;
  u32 segment_index;
  if (segment == 0u) {
    segment_index = 0;
  } else if (segment == 4u) {
    segment_index = 1;
  } else if (segment == 5u) {
    segment_index = 2;
  } else {
    return false;
  }
  u32 const paddr = pc & BUS_PHYSICAL_MASK;
  u32 page;
  if (paddr < BUS_RAM_MIRROR_MAX) {
    page = paddr >> BLOCK_CHUNK_SHIFT;
  } else if (paddr >= BUS_BIOS_BASE && paddr < BUS_BIOS_MIRROR_END) {
    page =
        BLOCK_CHUNK_RAM_PAGES + ((paddr - BUS_BIOS_BASE) >> BLOCK_CHUNK_SHIFT);
  } else {
    return false;
  }
  *out = segment_index * BLOCK_CHUNK_PAGES_PER_SEGMENT + page;
  return true;
}

static CachedBlock* block_find(CodeCache* cache, u32 pc) {
  u32 chunk = 0;
  if (!block_chunk_index(pc, &chunk)) {
    return nullptr;
  }
  u16* slots = cache->block_pages[chunk];
  if (slots == nullptr) {
    return nullptr;
  }
  u16 const index = slots[chunk_slot_index(pc)];
  if (index == BLOCK_NO_INDEX) {
    return nullptr;
  }
  CachedBlock* block = &cache->blocks[index];
  DCHECK(block->pc == pc);
  return block;
}

static u16* block_chunk_alloc(CodeCache* cache) {
  u16* slots = cache->free_chunk;
  if (slots != nullptr) {
    mem_copy(&cache->free_chunk, slots, (iz)sizeof(cache->free_chunk));
  } else {
    slots =
        (u16*)arena_push(cache->arena, (iz)sizeof(u16) * BLOCK_CHUNK_SLOT_COUNT,
                         (iz)alignof(u16*));
  }
  for (u32 i = 0; i < BLOCK_CHUNK_SLOT_COUNT; i++) {
    slots[i] = BLOCK_NO_INDEX;
  }
  return slots;
}

static void block_chunk_release(CodeCache* cache, u32 chunk, u16* slots) {
  cache->block_pages[chunk] = nullptr;
  mem_copy(slots, &cache->free_chunk, (iz)sizeof(cache->free_chunk));
  cache->free_chunk = slots;
}

static void block_detach_page(CachedBlock* block) {
  block->page_next = BLOCK_NO_INDEX;
  block->flags &= (u8)~BLOCK_FLAG_RESIDENT;
}

static void block_unlink(CodeCache* cache, CachedBlock* block) {
  if ((block->flags & BLOCK_FLAG_RESIDENT) == 0) {
    return;
  }
  u32 chunk = 0;
  CHECK(block_chunk_index(block->pc, &chunk));
  u16* slots = cache->block_pages[chunk];
  if (slots != nullptr) {
    u16 const index = block_index(cache, block);
    u16* slot = &slots[chunk_slot_index(block->pc)];
    if (*slot == index) {
      *slot = BLOCK_NO_INDEX;
    }
    bool any_resident = false;
    for (u32 i = 0; i < BLOCK_CHUNK_SLOT_COUNT; i++) {
      if (slots[i] != BLOCK_NO_INDEX) {
        any_resident = true;
        break;
      }
    }
    if (!any_resident) {
      block_chunk_release(cache, chunk, slots);
    }
  }
  block_detach_page(block);
}

static void block_insert(CodeCache* cache, CachedBlock* block, u32 pc) {
  u32 chunk = 0;
  CHECK(block_chunk_index(pc, &chunk));
  u16* slots = cache->block_pages[chunk];
  if (slots == nullptr) {
    slots = block_chunk_alloc(cache);
    cache->block_pages[chunk] = slots;
  }
  u16 const index = block_index(cache, block);
  slots[chunk_slot_index(pc)] = index;
  block->page_next = BLOCK_NO_INDEX;
  block->flags |= BLOCK_FLAG_RESIDENT;
}

static CachedBlock* block_alloc(CodeCache* cache) {
  if (cache->free_block != BLOCK_NO_INDEX) {
    u16 const index = cache->free_block;
    CachedBlock* block = &cache->blocks[index];
    cache->free_block = block->page_next;
    block_detach_page(block);
    return block;
  }
  if (cache->evict_cursor >= (u16)cache->block_count) {
    cache->evict_cursor = 0;
  }
  CachedBlock* block = &cache->blocks[cache->evict_cursor++];
  block_unlink(cache, block);
  block_detach_page(block);
  return block;
}

// Classifies one instruction into a cached op. Operand fields are copied, the
// immediate/target/command is precomputed into `aux`, and the block builder is
// told whether the instruction ends the block.
static void decode_cached_op(Bus* bus, u32 pc, u32 inst, CachedOp* op,
                             bool* control, bool* ends) {
  InstFields f = decode_fields(inst);

  op->aux = 0;
  op->id = BlockOp::Illegal;
  op->rs = (u8)f.rs;
  op->rt = (u8)f.rt;
  op->rd = (u8)f.rd;
  op->sa = (u8)f.sa;
  op->funct = (u8)f.funct;
  op->writes_reg = BLOCK_NO_REGISTER;
  op->flags = 0;
  op->fetch_cycles = (u8)bus_fetch_cycles(bus, pc);
  op->load_mode = BLOCK_LOAD_DELAYED;
  *control = false;
  *ends = false;

  u32 opcode = inst >> INST_OPCODE_SHIFT;
  switch (opcode) {
  case 0x00:
    switch (f.funct) {
    case 0x00:
      if (inst == BLOCK_INSTRUCTION_NOP) {
        op->id = BlockOp::Nop;
      } else {
        set_rd_op(op, BlockOp::Sll);
      }
      break;
    case 0x02:
      set_rd_op(op, BlockOp::Srl);
      break;
    case 0x03:
      set_rd_op(op, BlockOp::Sra);
      break;
    case 0x04:
      set_rd_op(op, BlockOp::Sllv);
      break;
    case 0x06:
      set_rd_op(op, BlockOp::Srlv);
      break;
    case 0x07:
      set_rd_op(op, BlockOp::Srav);
      break;
    case 0x08:
      op->id = BlockOp::Jr;
      *control = true;
      break;
    case 0x09:
      set_rd_op(op, BlockOp::Jalr);
      *control = true;
      break;
    case 0x0C:
      op->id = BlockOp::Syscall;
          break;
    case 0x0D:
      op->id = BlockOp::Break;
          break;
    case 0x10:
      set_rd_op(op, BlockOp::Mfhi);
      break;
    case 0x11:
      op->id = BlockOp::Mthi;
      break;
    case 0x12:
      set_rd_op(op, BlockOp::Mflo);
      break;
    case 0x13:
      op->id = BlockOp::Mtlo;
      break;
    case 0x18:
      op->id = BlockOp::Mult;
      break;
    case 0x19:
      op->id = BlockOp::Multu;
      break;
    case 0x1A:
      op->id = BlockOp::Div;
      break;
    case 0x1B:
      op->id = BlockOp::Divu;
      break;
    case 0x20:
      set_rd_op(op, BlockOp::Add);
      break;
    case 0x21:
      set_rd_op(op, BlockOp::Addu);
      break;
    case 0x22:
      set_rd_op(op, BlockOp::Sub);
      break;
    case 0x23:
      set_rd_op(op, BlockOp::Subu);
      break;
    case 0x24:
      set_rd_op(op, BlockOp::And);
      break;
    case 0x25:
      set_rd_op(op, BlockOp::Or);
      break;
    case 0x26:
      set_rd_op(op, BlockOp::Xor);
      break;
    case 0x27:
      set_rd_op(op, BlockOp::Nor);
      break;
    case 0x2A:
      set_rd_op(op, BlockOp::Slt);
      break;
    case 0x2B:
      set_rd_op(op, BlockOp::Sltu);
      break;
    default:
      break;
    }
    break;

  case 0x01:
    op->id = BlockOp::Regimm;
    op->aux = branch_target(pc, f);
    if ((f.rt & 0x1Eu) == 0x10u) {
      set_writes(op, 31);
    }
    *control = true;
    break;

  case 0x02:
    op->id = BlockOp::J;
    op->aux = jump_target(pc, f);
    *control = true;
    break;

  case 0x03:
    op->id = BlockOp::Jal;
    op->aux = jump_target(pc, f);
    set_writes(op, 31);
    *control = true;
    break;

  case 0x04:
    op->id = BlockOp::Beq;
    op->aux = branch_target(pc, f);
    *control = true;
    break;

  case 0x05:
    op->id = BlockOp::Bne;
    op->aux = branch_target(pc, f);
    *control = true;
    break;

  case 0x06:
    op->id = BlockOp::Blez;
    op->aux = branch_target(pc, f);
    *control = true;
    break;

  case 0x07:
    op->id = BlockOp::Bgtz;
    op->aux = branch_target(pc, f);
    *control = true;
    break;

  case 0x08:
    set_rt_op(op, BlockOp::Addi, imm_se(f));
    break;

  case 0x09:
    set_rt_op(op, BlockOp::Addiu, imm_se(f));
    break;

  case 0x0A:
    set_rt_op(op, BlockOp::Slti, imm_se(f));
    break;

  case 0x0B:
    set_rt_op(op, BlockOp::Sltiu, imm_se(f));
    break;

  case 0x0C:
    set_rt_op(op, BlockOp::Andi, f.imm);
    break;

  case 0x0D:
    set_rt_op(op, BlockOp::Ori, f.imm);
    break;

  case 0x0E:
    set_rt_op(op, BlockOp::Xori, f.imm);
    break;

  case 0x0F:
    set_rt_op(op, BlockOp::Lui, f.imm);
    break;

  case 0x10:
    decode_coprocessor(op, BlockOp::Cop0, f);
    // Interrupt-enable changes take effect at the next block.
    if (cop0_writes_sr(f.rs, f.rd, f.funct)) {
      *ends = true;
    }
    break;

  case 0x11:
    decode_coprocessor(op, BlockOp::Cop1, f);
    break;

  case 0x12:
    if (f.rs == 8) {
      op->id = BlockOp::Bc2;
      op->aux = branch_target(pc, f);
      *control = true;
    } else {
      op->id = BlockOp::Cop2;
          if (gte_reads_reg(f.rs)) {
        set_writes(op, f.rt);
        // A GTE register read has the same load-delay behavior as an
        // integer load.
        op->flags |= BLOCK_OP_LOADS;
      }
      if (f.rs >= 16) {
        op->aux = inst & COP2_COMMAND_MASK;
      }
    }
    break;

  case 0x13:
    decode_coprocessor(op, BlockOp::Cop3, f);
    break;

  case 0x20:
    set_rt_op(op, BlockOp::Lb, imm_se(f), BLOCK_OP_LOADS);
    break;
  case 0x21:
    set_rt_op(op, BlockOp::Lh, imm_se(f), BLOCK_OP_LOADS);
    break;
  case 0x22:
    set_rt_op(op, BlockOp::Lwl, imm_se(f), BLOCK_OP_LOADS);
    break;
  case 0x23:
    set_rt_op(op, BlockOp::Lw, imm_se(f), BLOCK_OP_LOADS);
    break;
  case 0x24:
    set_rt_op(op, BlockOp::Lbu, imm_se(f), BLOCK_OP_LOADS);
    break;
  case 0x25:
    set_rt_op(op, BlockOp::Lhu, imm_se(f), BLOCK_OP_LOADS);
    break;
  case 0x26:
    set_rt_op(op, BlockOp::Lwr, imm_se(f), BLOCK_OP_LOADS);
    break;

  case 0x28:
    set_imm_op(op, BlockOp::Sb, imm_se(f), BLOCK_OP_STORE);
    break;
  case 0x29:
    set_imm_op(op, BlockOp::Sh, imm_se(f), BLOCK_OP_STORE);
    break;
  case 0x2A:
    set_imm_op(op, BlockOp::Swl, imm_se(f),
               BLOCK_OP_STORE);
    break;
  case 0x2B:
    set_imm_op(op, BlockOp::Sw, imm_se(f), BLOCK_OP_STORE);
    break;
  case 0x2E:
    set_imm_op(op, BlockOp::Swr, imm_se(f),
               BLOCK_OP_STORE);
    break;

  case 0x30:
    set_imm_op(op, BlockOp::Lwc0, imm_se(f));
    break;
  case 0x31:
    set_imm_op(op, BlockOp::Lwc1, imm_se(f));
    break;
  case 0x32:
    set_imm_op(op, BlockOp::Lwc2, imm_se(f));
    break;
  case 0x33:
    set_imm_op(op, BlockOp::Lwc3, imm_se(f));
    break;

  case 0x38:
    set_imm_op(op, BlockOp::Swc0, imm_se(f),
               BLOCK_OP_STORE);
    break;
  case 0x39:
    set_imm_op(op, BlockOp::Swc1, imm_se(f),
               BLOCK_OP_STORE);
    break;
  case 0x3A:
    set_imm_op(op, BlockOp::Swc2, imm_se(f),
               BLOCK_OP_STORE);
    break;
  case 0x3B:
    set_imm_op(op, BlockOp::Swc3, imm_se(f),
               BLOCK_OP_STORE);
    break;

  default:
    break;
  }

  if (block_op_is_local(op->id)) {
    op->flags |= BLOCK_OP_LOCAL;
  }
}

static bool op_queues_load(CachedOp const* op) {
  switch ((BlockOp)op->id) {
  case BlockOp::Lb:
  case BlockOp::Lh:
  case BlockOp::Lwl:
  case BlockOp::Lw:
  case BlockOp::Lbu:
  case BlockOp::Lhu:
  case BlockOp::Lwr:
    return true;
  case BlockOp::Cop2:
    return gte_reads_reg(op->rs);
  default:
    return false;
  }
}

// Whether the successor reads `reg` as an operand. Used to decide whether a
// load's result can commit immediately, must stay delayed for the next
// instruction, or is overwritten before being read.
bool op_reads_reg(CachedOp const* op, u32 reg) {
  if (reg >= BLOCK_NO_REGISTER) {
    return false;
  }
  switch ((BlockOp)op->id) {
  case BlockOp::Nop:
  case BlockOp::Illegal:
  case BlockOp::J:
  case BlockOp::Jal:
  case BlockOp::Syscall:
  case BlockOp::Break:
  case BlockOp::Mfhi:
  case BlockOp::Mflo:
  case BlockOp::Lui:
  case BlockOp::Bc2:
  case BlockOp::Cop1:
  case BlockOp::Cop3:
  case BlockOp::Lwc0:
  case BlockOp::Lwc1:
  case BlockOp::Lwc3:
  case BlockOp::Swc0:
  case BlockOp::Swc1:
  case BlockOp::Swc3:
    return false;

  case BlockOp::Sll:
  case BlockOp::Srl:
  case BlockOp::Sra:
    return reg == op->rt;
  case BlockOp::Sllv:
  case BlockOp::Srlv:
  case BlockOp::Srav:
    return reg == op->rt || reg == op->rs;
  case BlockOp::Jr:
  case BlockOp::Jalr:
  case BlockOp::Mthi:
  case BlockOp::Mtlo:
  case BlockOp::Regimm:
  case BlockOp::Blez:
  case BlockOp::Bgtz:
  case BlockOp::Addi:
  case BlockOp::Addiu:
  case BlockOp::Slti:
  case BlockOp::Sltiu:
  case BlockOp::Andi:
  case BlockOp::Ori:
  case BlockOp::Xori:
    return reg == op->rs;
  case BlockOp::Mult:
  case BlockOp::Multu:
  case BlockOp::Div:
  case BlockOp::Divu:
  case BlockOp::Add:
  case BlockOp::Addu:
  case BlockOp::Sub:
  case BlockOp::Subu:
  case BlockOp::And:
  case BlockOp::Or:
  case BlockOp::Xor:
  case BlockOp::Nor:
  case BlockOp::Slt:
  case BlockOp::Sltu:
  case BlockOp::Beq:
  case BlockOp::Bne:
    return reg == op->rs || reg == op->rt;

  case BlockOp::Cop0:
    return op->rs == COP0_RS_MTC0 && reg == op->rt;
  case BlockOp::Cop2:
    return (op->rs == COP2_RS_MTC2 || op->rs == COP2_RS_CTC2) &&
           reg == op->rt;

  case BlockOp::Lb:
  case BlockOp::Lh:
  case BlockOp::Lw:
  case BlockOp::Lbu:
  case BlockOp::Lhu:
    return reg == op->rs;
  case BlockOp::Lwl:
  case BlockOp::Lwr:
    // The merge base reads the destination as well as the address.
    return reg == op->rs || reg == op->rt;
  case BlockOp::Sb:
  case BlockOp::Sh:
  case BlockOp::Sw:
  case BlockOp::Swl:
  case BlockOp::Swr:
    return reg == op->rs || reg == op->rt;
  case BlockOp::Lwc2:
  case BlockOp::Swc2:
    return reg == op->rs;
  }
  return false;
}

// Classifies the load-delay mode for a sequence of decoded ops: a load whose
// successor neither reads nor overwrites its destination can commit
// immediately, a successor that writes the destination cancels the load, and
// a successor that reads it keeps the documented delay.
static void assign_load_modes(CachedOp* ops, u32 count) {
  for (u32 i = 0; i + 1 < count; i++) {
    CachedOp* op = &ops[i];
    if (!op_queues_load(op)) {
      continue;
    }
    CachedOp const* next = &ops[i + 1];
    if (op_reads_reg(next, op->writes_reg)) {
      op->load_mode = BLOCK_LOAD_DELAYED;
    } else if (next->writes_reg == op->writes_reg) {
      op->load_mode = BLOCK_LOAD_CANCEL;
    } else {
      op->load_mode = BLOCK_LOAD_IMMEDIATE;
    }
  }
}

static bool spin_pure_local_op(BlockOp id) {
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
  case BlockOp::Addiu:
  case BlockOp::Slti:
  case BlockOp::Sltiu:
  case BlockOp::Andi:
  case BlockOp::Ori:
  case BlockOp::Xori:
  case BlockOp::Lui:
    return true;
  default:
    return false;
  }
}

// A spin candidate is a straight-line block ending in a branch back to its own
// first instruction, with only pure local ALU ops and aligned loads whose base
// register is not written earlier in the block. Load addresses are therefore
// computed from the entry register state and can be checked by the runner
// before fast-forwarding a fixed-point iteration.
static bool block_is_spin_candidate(CachedBlock const* block) {
  if ((block->flags & (BLOCK_FLAG_LOW_RAM | BLOCK_FLAG_WRITES_SR)) != 0 ||
      block->side_exit_count != 0) {
    return false;
  }
  u8 const count = block->count;
  if (count < 2 || block->slot_index != count - 1) {
    return false;
  }
  u32 const branch_index = (u32)count - 2;
  CachedOp const* branch = &block->ops[branch_index];
  BlockOp const branch_id = (BlockOp)branch->id;
  bool const branch_ok = branch_id == BlockOp::Beq ||
                         branch_id == BlockOp::Bne ||
                         branch_id == BlockOp::Blez ||
                         branch_id == BlockOp::Bgtz || branch_id == BlockOp::J;
  if (!branch_ok || branch->aux != block->pc) {
    return false;
  }
  CachedOp const* slot = &block->ops[count - 1];
  if ((slot->flags & BLOCK_OP_DELAY_SLOT) == 0 ||
      !spin_pure_local_op((BlockOp)slot->id)) {
    return false;
  }
  bool has_load = false;
  u32 load_dest_mask = 0;
  u32 local_write_mask = 0;
  for (u32 i = 0; i < branch_index; i++) {
    CachedOp const* op = &block->ops[i];
    BlockOp const id = (BlockOp)op->id;
    if (spin_pure_local_op(id)) {
      if (op->writes_reg < BLOCK_NO_REGISTER) {
        local_write_mask |= 1u << op->writes_reg;
      }
      continue;
    }
    bool const load = id == BlockOp::Lb || id == BlockOp::Lbu ||
                      id == BlockOp::Lh || id == BlockOp::Lhu ||
                      id == BlockOp::Lw;
    if (!load || (op->flags & BLOCK_OP_LOADS) == 0) {
      return false;
    }
    has_load = true;
    if (op->rt < BLOCK_NO_REGISTER) {
      load_dest_mask |= 1u << op->rt;
    }
    for (u32 j = 0; j < i; j++) {
      if (block->ops[j].writes_reg == op->rs) {
        return false;
      }
    }
  }
  if (slot->writes_reg < BLOCK_NO_REGISTER) {
    local_write_mask |= 1u << slot->writes_reg;
  }
  // State-changing loop scaffolding (timeout counters, delay loops) keeps a
  // register that is not a load destination; those loops cannot reach a fixed
  // point and would only lose chaining. Load-free unconditional self-jumps
  // remain candidates because they cannot leave the loop on their own.
  if ((local_write_mask & ~load_dest_mask) != 0) {
    return false;
  }
  if (!has_load && branch_id != BlockOp::J) {
    return false;
  }
  return true;
}

void code_cache_compiled_remove(CodeCache* cache, CachedBlock* block) {
  u16 const position = block->compiled_index;
  if (position == BLOCK_NO_INDEX) {
    return;
  }
  DCHECK(position < cache->compiled_count);
  u32 const last_position = cache->compiled_count - 1u;
  u16 const last_block = cache->compiled_blocks[last_position];
  cache->compiled_count = last_position;
  if ((u32)position != last_position) {
    cache->compiled_blocks[position] = last_block;
    cache->blocks[last_block].compiled_index = position;
  }
  block->compiled_index = BLOCK_NO_INDEX;
}

void code_cache_clear_jit_state(CachedBlock* block) {
  block->jit_entry = nullptr;
  block->jit_chain_entry = nullptr;
  block->jit_span_rx = nullptr;
  block->jit_body_entry = nullptr;
  block->jit_next_pc = 0;
  block->jit_next_pc2 = 0;
  block->jit_next_block = nullptr;
  block->jit_next_block2 = nullptr;
  block->chain_block = nullptr;
  block->jit_state = JitState::None;
  block->hot = 0;
}

static void compiled_list_add(CodeCache* cache, CachedBlock* block) {
  DCHECK(cache->compiled_count < cache->block_count);
  u16 const index = block_index(cache, block);
  block->compiled_index = (u16)cache->compiled_count;
  cache->compiled_blocks[cache->compiled_count++] = index;
}

static bool fetch_block_word(Bus* bus, u32 addr, u32* out) {
  bus->fault = false;
  u32 inst = bus_fetch32(bus, addr);
  if (bus->fault) {
    bus->fault = false;
    return false;
  }
  *out = inst;
  return true;
}

static void mark_ram_code_range(CodeCache* cache, u32 pc, u32 word_count) {
  for (u32 i = 0; i < word_count; i++) {
    u32 const paddr = (pc + i * BLOCK_INSTRUCTION_BYTES) & (BUS_RAM_SIZE - 1u);
    u32 const word = ram_code_word_index(paddr);
    cache->ram_code_bits[ram_code_byte_index(word)] |= ram_code_bit_mask(word);
  }
}

static bool low_ram_words_match(Bus const* bus, u32 pc,
                                CachedBlock const* block) {
  // Kernel-patched low RAM can change without a guest cache flush. Compare
  // the cached words directly against the RAM backing; a block never crosses
  // the 64 KiB low-RAM boundary.
  u32 const offset = pc & (BUS_LOW_RAM_SIZE - 1u);
  DCHECK(offset + (u32)block->count * BLOCK_INSTRUCTION_BYTES <=
         BUS_LOW_RAM_SIZE);
  return memcmp(bus->ram + offset, block->words,
                (iz)block->count * (iz)sizeof(u32)) == 0;
}

static CachedBlock* code_cache_build(CodeCache* cache, Bus* bus, u32 pc,
                                     CachedBlock* block, bool resident,
                                     u32 const* watch_pc, iz watch_count) {
  code_cache_compiled_remove(cache, block);
  if (block->jit_span_rx != nullptr && cache->jit != nullptr &&
      cache->jit->retire != nullptr) {
    cache->jit->retire(cache->jit->ctx, block->jit_span_rx);
  }
  code_cache_clear_jit_state(block);
  block->pc = pc;
  block->generation = bus->code_generation;
  block->map_generation = bus->map_generation;
  block->icache_epoch = 0;
  block->slot_index = BLOCK_NO_SLOT;
  block->side_exit_count = 0;
  u8 flags = cache->trace ? (u8)BLOCK_FLAG_TRACE : 0;
  if (resident && (block->flags & BLOCK_FLAG_RESIDENT) != 0) {
    flags |= BLOCK_FLAG_RESIDENT;
  }
  block->flags = flags;
  block->count = 0;
  bool const low_ram = bus_fetch_is_low_ram(bus, pc);
  if (low_ram) {
    block->flags |= BLOCK_FLAG_LOW_RAM;
  }

  auto fetchable = [&](u32 addr) {
    return bus_fetch_is_cacheable(bus, addr) &&
           bus_fetch_is_low_ram(bus, addr) == low_ram;
  };

  u32 addr = pc;
  iz n = 0;
  while (n < BLOCK_MAX_OPS) {
    if (watch_contains(watch_pc, watch_count, addr) || !fetchable(addr)) {
      break;
    }

    u32 inst = 0;
    if (!fetch_block_word(bus, addr, &inst)) {
      break;
    }

    CachedOp op{};
    bool control = false;
    bool ends = false;
    decode_cached_op(bus, addr, inst, &op, &control, &ends);
    if (op_writes_sr(&op)) {
      block->flags |= BLOCK_FLAG_WRITES_SR;
    }
    mem_copy(&block->ops[n], &op, (iz)sizeof(CachedOp));
    block->words[n] = inst;
    n++;

    if (ends) {
      break;
    }
    if (!control) {
      addr += BLOCK_INSTRUCTION_BYTES;
      continue;
    }

    // Reserve room for the delay slot. If it is not fetchable, stop before
    // the branch instead of building a block the runner cannot complete.
    if (n >= BLOCK_MAX_OPS) {
      n--;
      break;
    }
    u32 slot_addr = addr + BLOCK_INSTRUCTION_BYTES;
    if (watch_contains(watch_pc, watch_count, slot_addr) ||
        !fetchable(slot_addr)) {
      n--;
      break;
    }

    u32 slot_inst = 0;
    if (!fetch_block_word(bus, slot_addr, &slot_inst)) {
      n--;
      break;
    }

    CachedOp slot{};
    bool slot_control = false;
    bool slot_ends = false;
    decode_cached_op(bus, slot_addr, slot_inst, &slot, &slot_control,
                     &slot_ends);
    (void)slot_control;
    (void)slot_ends;
    if (op_writes_sr(&slot)) {
      block->flags |= BLOCK_FLAG_WRITES_SR;
    }
    slot.flags |= BLOCK_OP_DELAY_SLOT;

    bool const trace_branch =
        trace_side_exit_eligible(cache->trace, &op, addr, slot_inst, (u32)n,
                                 block->side_exit_count);
    if (trace_branch) {
      slot.flags |= BLOCK_OP_SIDE_EXIT;
    }

    mem_copy(&block->ops[n], &slot, (iz)sizeof(CachedOp));
    block->words[n] = slot_inst;
    n++;
    if (trace_branch) {
      block->side_exit_count++;
      addr = slot_addr + BLOCK_INSTRUCTION_BYTES;
      continue;
    }
    block->slot_index = (u8)(n - 1);
    break;
  }

  assign_load_modes(block->ops, (u32)n);

  if (block->slot_index > 0) {
    BlockOp const branch = (BlockOp)block->ops[block->slot_index - 1].id;
    if (branch == BlockOp::Jal || branch == BlockOp::Jalr) {
      block->flags |= BLOCK_FLAG_ENDS_CALL;
    } else if (branch == BlockOp::Jr) {
      block->flags |= BLOCK_FLAG_ENDS_RETURN;
    }
  }
  block->count = (u8)n;
  if (n == 0) {
    if (!resident) {
      u16 const index = block_index(cache, block);
      block->page_next = cache->free_block;
      cache->free_block = index;
    }
    return nullptr;
  }
  cache->icache_active = true;
  if (block_is_spin_candidate(block)) {
    block->flags |= BLOCK_FLAG_SPIN;
  }
  if (!resident) {
    block_insert(cache, block, pc);
  }
  if (bus_fetch_is_ram(bus, pc) || bus_fetch_is_low_ram(bus, pc)) {
    mark_ram_code_range(cache, pc, (u32)n);
  }
  return block;
}

void code_cache_init(CodeCache* cache, Arena* arena) {
  CHECK(cache);
  CHECK(arena);
  cache->blocks = push_array_no_zero(arena, CachedBlock, BLOCK_CACHE_BLOCKS);
  cache->block_count = BLOCK_CACHE_BLOCKS;
  cache->block_pages = push_array_no_zero(arena, u16*, BLOCK_PAGE_LUT_SIZE);
  mem_zero(cache->block_pages, (iz)sizeof(u16*) * (iz)BLOCK_PAGE_LUT_SIZE);
  cache->ram_code_bits = push_array_no_zero(arena, u8, RAM_CODE_BYTES);
  mem_zero(cache->ram_code_bits, (iz)RAM_CODE_BYTES);
  mem_set(cache->icache_line, 0xFF, (iz)sizeof(cache->icache_line));
  // Start above zero so a freshly built block that has not been entered
  // through the line model cannot match the current epoch.
  cache->icache_epoch = 1;
  cache->icache_code_generation = 0;
  cache->icache_active = false;
  cache->compiled_blocks = push_array_no_zero(arena, u16, BLOCK_CACHE_BLOCKS);
  cache->compiled_count = 0;
  cache->arena = arena;
  cache->free_chunk = nullptr;
  for (u32 i = 0; i < BLOCK_CACHE_BLOCKS; i++) {
    cache->blocks[i].flags = 0;
    cache->blocks[i].jit_span_rx = nullptr;
    cache->blocks[i].jit_next_pc2 = 0;
    cache->blocks[i].jit_next_block2 = nullptr;
    cache->blocks[i].compiled_index = BLOCK_NO_INDEX;
    cache->blocks[i].page_next =
        i + 1 < BLOCK_CACHE_BLOCKS ? (u16)(i + 1) : (u16)BLOCK_NO_INDEX;
  }
  cache->free_block = 0;
  cache->evict_cursor = 0;
  cache->enabled = true;
  cache->trace = false;
  cache->no_chain = false;
  cache->jit = nullptr;
  cache->jit_generation = 0;
  cache->jit_map_generation = 0;
  cache->jit_watch_pc = nullptr;
  cache->jit_watch_count = 0;
  cache->jit_ras_top = 0;
  mem_zero(cache->jit_ras_pc, (iz)sizeof(cache->jit_ras_pc));
  mem_zero(cache->jit_ras_block, (iz)sizeof(cache->jit_ras_block));
  cache->stats = nullptr;
}

bool code_cache_words_match(CachedBlock const* block, Bus* bus) {
  bus->fault = false;
  for (u32 i = 0; i < block->count; i++) {
    u32 inst = 0;
    if (!fetch_block_word(bus, block->pc + 4u * i, &inst) ||
        inst != block->words[i]) {
      return false;
    }
  }
  return true;
}

static void code_cache_icache_sync_generation(CodeCache* cache, Bus* bus) {
  if (cache->icache_code_generation == bus->code_generation) {
    return;
  }
  // A FlushCache (or other code-generation change) clears every line's tag
  // on hardware; the next fetches refill lines from RAM.
  mem_set(cache->icache_line, 0xFF, (iz)sizeof(cache->icache_line));
  cache->icache_code_generation = bus->code_generation;
  cache->icache_epoch++;
}

bool code_cache_icache_enter(CodeCache* cache, Bus* bus, CachedBlock* block) {
  DCHECK(cache);
  DCHECK(bus);
  DCHECK(block);
  code_cache_icache_sync_generation(cache, bus);
  if (block->count == 0) {
    block->icache_epoch = cache->icache_epoch;
    return true;
  }
  u32 const start = block->pc & BUS_PHYSICAL_MASK;
  u32 const bytes = (u32)block->count * BLOCK_INSTRUCTION_BYTES;
  u32 pos = 0;
  bool evicted = false;
  while (pos < bytes) {
    u32 const addr = start + pos;
    u32 const index = (addr >> 4) & (BLOCK_ICACHE_LINES - 1u);
    u32 const tag = addr & ~0xFFFu;
    if (cache->icache_line[index] != tag) {
      cache->icache_line[index] = tag;
      evicted = true;
    }
    u32 const in_line = addr & 0xFu;
    u32 const step = 16u - in_line;
    u32 const left = bytes - pos;
    pos += step < left ? step : left;
  }
  if (evicted) {
    cache->icache_epoch++;
  }
  block->icache_epoch = cache->icache_epoch;
  return !evicted || code_cache_words_match(block, bus);
}

void code_cache_icache_fetch(CodeCache* cache, Bus* bus, u32 pc) {
  DCHECK(cache);
  DCHECK(bus);
  if (!cache->icache_active) {
    return;
  }
  code_cache_icache_sync_generation(cache, bus);
  u32 const paddr = pc & BUS_PHYSICAL_MASK;
  u32 const index = (paddr >> 4) & (BLOCK_ICACHE_LINES - 1u);
  u32 const tag = paddr & ~0xFFFu;
  if (cache->icache_line[index] != tag) {
    cache->icache_line[index] = tag;
    cache->icache_epoch++;
  }
}

void code_cache_note_dma_ram_range(CodeCache* cache, Bus* bus, u32 address,
                                   u32 words) {
  DCHECK(cache);
  DCHECK(bus);
  DCHECK(cache->ram_code_bits);
  // Callers pass a contiguous physical-RAM run, so the covered bits are a
  // single span within ram_code_bits.
  u32 const first_word = ram_code_word_index(address);
  u32 const last_word = first_word + words;
  u8 const* bits = cache->ram_code_bits;
  for (u32 word = first_word; word < last_word;) {
    u32 const bit_offset = word & RAM_CODE_WORD_MASK;
    u32 const remaining = last_word - word;
    u32 const byte_bits = RAM_CODE_BYTE_BITS - bit_offset;
    u32 const bit_count = remaining < byte_bits ? remaining : byte_bits;
    u8 const mask = (u8)(((1u << bit_count) - 1u) << bit_offset);
    if ((bits[ram_code_byte_index(word)] & mask) != 0) {
      bus->code_generation++;
      bus->immediate = true;
      return;
    }
    word += bit_count;
  }
}

void code_cache_note_low_ram_write(CodeCache* cache, Bus* bus, u32 address) {
  DCHECK(cache);
  DCHECK(bus);
  DCHECK(cache->ram_code_bits);
  u32 const word = (address & (BUS_LOW_RAM_SIZE - 1u)) >> BLOCK_WORD_SHIFT;
  if (ram_code_bit_set(cache, word)) {
    bus->code_generation++;
  }
  for (u32 i = 0; i < cache->block_count; i++) {
    CachedBlock* block = &cache->blocks[i];
    if ((block->flags & BLOCK_FLAG_LOW_RAM) != 0) {
      block->jit_chain_entry = nullptr;
    }
  }
}

bool code_cache_refresh_fetch_cycles(Bus* bus, CachedBlock* block) {
  DCHECK(bus);
  DCHECK(block);
  bool changed = false;
  for (u32 i = 0; i < block->count; i++) {
    u8 const cycles = (u8)bus_fetch_cycles(bus, block->pc + 4u * i);
    if (block->ops[i].fetch_cycles != cycles) {
      block->ops[i].fetch_cycles = cycles;
      changed = true;
    }
  }
  return changed;
}

static CachedBlock* code_cache_build_entered(CodeCache* cache, Bus* bus,
                                             u32 pc, CachedBlock* block,
                                             bool resident,
                                             u32 const* watch_pc,
                                             iz watch_count, bool enter) {
  CachedBlock* built =
      code_cache_build(cache, bus, pc, block, resident, watch_pc, watch_count);
  if (built != nullptr && enter) {
    (void)code_cache_icache_enter(cache, bus, built);
  }
  return built;
}

static CachedBlock* code_cache_lookup_impl(CodeCache* cache, Bus* bus, u32 pc,
                                           u32 const* watch_pc,
                                           iz watch_count, bool enter) {
  DCHECK(cache);
  DCHECK(cache->blocks);
  DCHECK(bus);
  code_cache_icache_sync_generation(cache, bus);

  CachedBlock* block = block_find(cache, pc);
  if (block != nullptr) {
    bool const trace_match =
        ((block->flags & BLOCK_FLAG_TRACE) != 0) == cache->trace;
    if (block->map_generation == bus->map_generation && block->count > 0 &&
        trace_match) {
      bool const stale = block->generation != bus->code_generation;
      if (!stale) {
        bool words_ok = true;
        if ((block->flags & BLOCK_FLAG_LOW_RAM) != 0 &&
            !(bus->low_ram_protected && !bus->low_ram_dirty)) {
          words_ok = low_ram_words_match(bus, pc, block);
        }
        if (words_ok) {
          if (!enter) {
            return block;
          }
          // Protected low-RAM views fault before stores change cached words.
          // Otherwise the block enters through the i-cache line model: a
          // resident line keeps stale instructions, while an evicted line
          // compares the cached words against current RAM.
          if (code_cache_icache_enter(cache, bus, block)) {
            return block;
          }
          block->count = 0;
        } else {
          block->count = 0;
        }
      }
      if (block->count > 0) {
        if (code_cache_words_match(block, bus)) {
          bool const costs_changed =
              code_cache_refresh_fetch_cycles(bus, block);
          if (costs_changed && block->jit_entry != nullptr) {
            return code_cache_build_entered(cache, bus, pc, block, true,
                                            watch_pc, watch_count, enter);
          }
          block->generation = bus->code_generation;
          if (!enter) {
            return block;
          }
          if (code_cache_icache_enter(cache, bus, block)) {
            return block;
          }
          block->count = 0;
        } else {
          block->count = 0;
        }
      }
    }
    return code_cache_build_entered(cache, bus, pc, block, true, watch_pc,
                                    watch_count, enter);
  }

  CachedBlock* fresh = block_alloc(cache);
  return code_cache_build_entered(cache, bus, pc, fresh, false, watch_pc,
                                  watch_count, enter);
}

CachedBlock* code_cache_lookup(CodeCache* cache, Bus* bus, u32 pc,
                               u32 const* watch_pc, iz watch_count) {
  return code_cache_lookup_impl(cache, bus, pc, watch_pc, watch_count, true);
}

CachedBlock* code_cache_lookup_hint(CodeCache* cache, Bus* bus, u32 pc,
                                    u32 const* watch_pc, iz watch_count) {
  return code_cache_lookup_impl(cache, bus, pc, watch_pc, watch_count, false);
}

void code_cache_decode_jit_ops(Bus* bus, CachedBlock const* block,
                               CachedOp* out_ops) {
  DCHECK(bus);
  DCHECK(block);
  DCHECK(out_ops);
  for (u32 i = 0; i < block->count; i++) {
    bool control = false;
    bool ends = false;
    decode_cached_op(bus, block->pc + 4u * i, block->words[i], &out_ops[i],
                     &control, &ends);
    (void)control;
    (void)ends;
  }
  if (block->slot_index != BLOCK_NO_SLOT) {
    out_ops[block->slot_index].flags |= BLOCK_OP_DELAY_SLOT;
  }
  bool const trace = (block->flags & BLOCK_FLAG_TRACE) != 0;
  u32 side_exits = 0;
  for (u32 i = 0; i + 1 < block->count; i++) {
    u32 const branch_pc = block->pc + i * BLOCK_INSTRUCTION_BYTES;
    if (!trace_side_exit_eligible(trace, &out_ops[i], branch_pc,
                                  block->words[i + 1], i + 1, side_exits)) {
      continue;
    }
    out_ops[i + 1].flags |= BLOCK_OP_DELAY_SLOT | BLOCK_OP_SIDE_EXIT;
    side_exits++;
  }
  assign_load_modes(out_ops, block->count);
}

bool code_cache_compile_jit(CodeCache* cache, Bus* bus, CachedBlock* block) {
  DCHECK(cache);
  DCHECK(bus);
  DCHECK(block);
  if (cache->jit == nullptr) {
    return false;
  }
  if (block->jit_entry != nullptr) {
    return true;
  }
  if (block->jit_state != JitState::None ||
      !bus_fetch_is_cacheable(bus, block->pc)) {
    return false;
  }
  if (block->hot < BLOCK_JIT_HOT_THRESHOLD) {
    block->hot++;
  }
  block->jit_entry = cache->jit->compile(cache->jit->ctx, bus, block);
  block->jit_state = block->jit_entry ? JitState::Compiled : JitState::Rejected;
  if (block->jit_entry != nullptr) {
    compiled_list_add(cache, block);
  }
  return block->jit_entry != nullptr;
}
