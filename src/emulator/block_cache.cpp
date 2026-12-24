#include "block_cache.h"

#include "bus.h"
#include "cpu.h"

static bool watch_contains(u32 const* watch_pc, iz watch_count, u32 addr) {
  for (iz i = 0; i < watch_count; i++) {
    if (watch_pc[i] == addr) {
      return true;
    }
  }
  return false;
}

static void set_writes(CachedOp* op, u32 reg) { op->writes_reg = (u8)reg; }

static bool op_writes_sr(CachedOp const* op) {
  if ((BlockOp)op->id != BlockOp::Cop0) {
    return false;
  }
  return (op->rs == 4 && op->rd == COP0_SR) ||
         (op->rs == 16 && op->funct == 0x10);
}

static u16 block_index(CodeCache const* cache, CachedBlock const* block) {
  return (u16)(block - cache->blocks);
}

static bool block_chunk_index(u32 pc, u32* out) {
  u32 const segment = pc >> 29;
  u32 const segment_index = segment == 4u ? 1u : (segment == 5u ? 2u : 0u);
  u32 const paddr = pc & 0x1FFFFFFFu;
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
  u16 const index = slots[(pc & (BLOCK_CHUNK_SIZE - 1u)) >> 2];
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

static void block_unlink(CodeCache* cache, CachedBlock* block) {
  if ((block->flags & BLOCK_FLAG_RESIDENT) == 0) {
    return;
  }
  u32 chunk = 0;
  CHECK(block_chunk_index(block->pc, &chunk));
  u16* slots = cache->block_pages[chunk];
  if (slots != nullptr) {
    u16 const index = block_index(cache, block);
    u16* slot = &slots[(block->pc & (BLOCK_CHUNK_SIZE - 1u)) >> 2];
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
  block->page_next = BLOCK_NO_INDEX;
  block->flags &= (u8)~BLOCK_FLAG_RESIDENT;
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
  slots[(pc & (BLOCK_CHUNK_SIZE - 1u)) >> 2] = index;
  block->page_next = BLOCK_NO_INDEX;
  block->flags |= BLOCK_FLAG_RESIDENT;
}

static CachedBlock* block_alloc(CodeCache* cache) {
  if (cache->free_block != BLOCK_NO_INDEX) {
    u16 const index = cache->free_block;
    CachedBlock* block = &cache->blocks[index];
    cache->free_block = block->page_next;
    block->flags &= (u8)~BLOCK_FLAG_RESIDENT;
    block->page_next = BLOCK_NO_INDEX;
    return block;
  }
  if (cache->evict_cursor >= (u16)cache->block_count) {
    cache->evict_cursor = 0;
  }
  CachedBlock* block = &cache->blocks[cache->evict_cursor++];
  block_unlink(cache, block);
  block->flags &= (u8)~BLOCK_FLAG_RESIDENT;
  block->page_next = BLOCK_NO_INDEX;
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
  op->writes_reg = 32;
  op->flags = 0;
  op->fetch_cycles = (u8)bus_fetch_cycles(bus, pc);
  op->load_mode = BLOCK_LOAD_DELAYED;
  *control = false;
  *ends = false;

  u32 opcode = inst >> 26;
  switch (opcode) {
  case 0x00:
    switch (f.funct) {
    case 0x00:
      if (inst == 0) {
        op->id = BlockOp::Nop;
      } else {
        op->id = BlockOp::Sll;
        set_writes(op, f.rd);
      }
      break;
    case 0x02:
      op->id = BlockOp::Srl;
      set_writes(op, f.rd);
      break;
    case 0x03:
      op->id = BlockOp::Sra;
      set_writes(op, f.rd);
      break;
    case 0x04:
      op->id = BlockOp::Sllv;
      set_writes(op, f.rd);
      break;
    case 0x06:
      op->id = BlockOp::Srlv;
      set_writes(op, f.rd);
      break;
    case 0x07:
      op->id = BlockOp::Srav;
      set_writes(op, f.rd);
      break;
    case 0x08:
      op->id = BlockOp::Jr;
      *control = true;
      break;
    case 0x09:
      op->id = BlockOp::Jalr;
      set_writes(op, f.rd);
      *control = true;
      break;
    case 0x0C:
      op->id = BlockOp::Syscall;
      op->flags |= BLOCK_OP_CAN_FAULT;
      break;
    case 0x0D:
      op->id = BlockOp::Break;
      op->flags |= BLOCK_OP_CAN_FAULT;
      break;
    case 0x10:
      op->id = BlockOp::Mfhi;
      set_writes(op, f.rd);
      break;
    case 0x11:
      op->id = BlockOp::Mthi;
      break;
    case 0x12:
      op->id = BlockOp::Mflo;
      set_writes(op, f.rd);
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
      op->id = BlockOp::Add;
      op->flags |= BLOCK_OP_CAN_FAULT;
      set_writes(op, f.rd);
      break;
    case 0x21:
      op->id = BlockOp::Addu;
      set_writes(op, f.rd);
      break;
    case 0x22:
      op->id = BlockOp::Sub;
      op->flags |= BLOCK_OP_CAN_FAULT;
      set_writes(op, f.rd);
      break;
    case 0x23:
      op->id = BlockOp::Subu;
      set_writes(op, f.rd);
      break;
    case 0x24:
      op->id = BlockOp::And;
      set_writes(op, f.rd);
      break;
    case 0x25:
      op->id = BlockOp::Or;
      set_writes(op, f.rd);
      break;
    case 0x26:
      op->id = BlockOp::Xor;
      set_writes(op, f.rd);
      break;
    case 0x27:
      op->id = BlockOp::Nor;
      set_writes(op, f.rd);
      break;
    case 0x2A:
      op->id = BlockOp::Slt;
      set_writes(op, f.rd);
      break;
    case 0x2B:
      op->id = BlockOp::Sltu;
      set_writes(op, f.rd);
      break;
    default:
      op->flags |= BLOCK_OP_CAN_FAULT;
      break;
    }
    break;

  case 0x01:
    op->id = BlockOp::Regimm;
    op->aux = pc + 4u + (imm_se(f) << 2);
    if ((f.rt & 0x1Eu) == 0x10u) {
      set_writes(op, 31);
    }
    *control = true;
    break;

  case 0x02:
    op->id = BlockOp::J;
    op->aux = ((pc + 4u) & 0xF0000000u) | (f.target << 2);
    *control = true;
    break;

  case 0x03:
    op->id = BlockOp::Jal;
    op->aux = ((pc + 4u) & 0xF0000000u) | (f.target << 2);
    set_writes(op, 31);
    *control = true;
    break;

  case 0x04:
    op->id = BlockOp::Beq;
    op->aux = pc + 4u + (imm_se(f) << 2);
    *control = true;
    break;

  case 0x05:
    op->id = BlockOp::Bne;
    op->aux = pc + 4u + (imm_se(f) << 2);
    *control = true;
    break;

  case 0x06:
    op->id = BlockOp::Blez;
    op->aux = pc + 4u + (imm_se(f) << 2);
    *control = true;
    break;

  case 0x07:
    op->id = BlockOp::Bgtz;
    op->aux = pc + 4u + (imm_se(f) << 2);
    *control = true;
    break;

  case 0x08:
    op->id = BlockOp::Addi;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_CAN_FAULT;
    set_writes(op, f.rt);
    break;

  case 0x09:
    op->id = BlockOp::Addiu;
    op->aux = imm_se(f);
    set_writes(op, f.rt);
    break;

  case 0x0A:
    op->id = BlockOp::Slti;
    op->aux = imm_se(f);
    set_writes(op, f.rt);
    break;

  case 0x0B:
    op->id = BlockOp::Sltiu;
    op->aux = imm_se(f);
    set_writes(op, f.rt);
    break;

  case 0x0C:
    op->id = BlockOp::Andi;
    op->aux = f.imm;
    set_writes(op, f.rt);
    break;

  case 0x0D:
    op->id = BlockOp::Ori;
    op->aux = f.imm;
    set_writes(op, f.rt);
    break;

  case 0x0E:
    op->id = BlockOp::Xori;
    op->aux = f.imm;
    set_writes(op, f.rt);
    break;

  case 0x0F:
    op->id = BlockOp::Lui;
    op->aux = f.imm;
    set_writes(op, f.rt);
    break;

  case 0x10:
    op->id = BlockOp::Cop0;
    op->flags |= BLOCK_OP_CAN_FAULT;
    if (f.rs == 0) {
      set_writes(op, f.rt);
    }
    // Interrupt-enable changes take effect at the next block.
    if (f.rs == 4 && f.rd == COP0_SR) {
      *ends = true;
    }
    if (f.rs == 16 && f.funct == 0x10) {
      *ends = true;
    }
    break;

  case 0x11:
    op->id = BlockOp::Cop1;
    op->flags |= BLOCK_OP_CAN_FAULT;
    if (f.rs == 0) {
      set_writes(op, f.rt);
    }
    break;

  case 0x12:
    if (f.rs == 8) {
      op->id = BlockOp::Bc2;
      op->aux = pc + 4u + (imm_se(f) << 2);
      *control = true;
    } else {
      op->id = BlockOp::Cop2;
      op->flags |= BLOCK_OP_CAN_FAULT;
      if (f.rs == 0 || f.rs == 2) {
        set_writes(op, f.rt);
        // A GTE register read has the same load-delay behavior as an
        // integer load.
        op->flags |= BLOCK_OP_LOADS;
      }
      if (f.rs >= 16) {
        op->aux = inst & 0x01FFFFFFu;
      }
    }
    break;

  case 0x13:
    op->id = BlockOp::Cop3;
    op->flags |= BLOCK_OP_CAN_FAULT;
    if (f.rs == 0) {
      set_writes(op, f.rt);
    }
    break;

  case 0x20:
    op->id = BlockOp::Lb;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_LOADS | BLOCK_OP_CAN_FAULT;
    set_writes(op, f.rt);
    break;
  case 0x21:
    op->id = BlockOp::Lh;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_LOADS | BLOCK_OP_CAN_FAULT;
    set_writes(op, f.rt);
    break;
  case 0x22:
    op->id = BlockOp::Lwl;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_LOADS | BLOCK_OP_CAN_FAULT;
    set_writes(op, f.rt);
    break;
  case 0x23:
    op->id = BlockOp::Lw;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_LOADS | BLOCK_OP_CAN_FAULT;
    set_writes(op, f.rt);
    break;
  case 0x24:
    op->id = BlockOp::Lbu;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_LOADS | BLOCK_OP_CAN_FAULT;
    set_writes(op, f.rt);
    break;
  case 0x25:
    op->id = BlockOp::Lhu;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_LOADS | BLOCK_OP_CAN_FAULT;
    set_writes(op, f.rt);
    break;
  case 0x26:
    op->id = BlockOp::Lwr;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_LOADS | BLOCK_OP_CAN_FAULT;
    set_writes(op, f.rt);
    break;

  case 0x28:
    op->id = BlockOp::Sb;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;
  case 0x29:
    op->id = BlockOp::Sh;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;
  case 0x2A:
    op->id = BlockOp::Swl;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;
  case 0x2B:
    op->id = BlockOp::Sw;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;
  case 0x2E:
    op->id = BlockOp::Swr;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;

  case 0x30:
    op->id = BlockOp::Lwc0;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_CAN_FAULT;
    break;
  case 0x31:
    op->id = BlockOp::Lwc1;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_CAN_FAULT;
    break;
  case 0x32:
    op->id = BlockOp::Lwc2;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_CAN_FAULT;
    break;
  case 0x33:
    op->id = BlockOp::Lwc3;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_CAN_FAULT;
    break;

  case 0x38:
    op->id = BlockOp::Swc0;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;
  case 0x39:
    op->id = BlockOp::Swc1;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;
  case 0x3A:
    op->id = BlockOp::Swc2;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;
  case 0x3B:
    op->id = BlockOp::Swc3;
    op->aux = imm_se(f);
    op->flags |= BLOCK_OP_STORE | BLOCK_OP_CAN_FAULT;
    break;

  default:
    op->flags |= BLOCK_OP_CAN_FAULT;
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
    return op->rs == 0 || op->rs == 2;
  default:
    return false;
  }
}

// Whether the successor reads `reg` as an operand. Used to decide whether a
// load's result can commit immediately, must stay delayed for the next
// instruction, or is overwritten before being read.
bool op_reads_reg(CachedOp const* op, u32 reg) {
  if (reg >= 32) {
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
    return op->rs == 4 && reg == op->rt;
  case BlockOp::Cop2:
    return (op->rs == 4 || op->rs == 6) && reg == op->rt;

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

static void compiled_list_remove(CodeCache* cache, CachedBlock* block) {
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

static void compiled_list_add(CodeCache* cache, CachedBlock* block) {
  if (block->compiled_index != BLOCK_NO_INDEX) {
    return;
  }
  DCHECK(cache->compiled_count < cache->block_count);
  u16 const index = block_index(cache, block);
  block->compiled_index = (u16)cache->compiled_count;
  cache->compiled_blocks[cache->compiled_count++] = index;
}

static CachedBlock* code_cache_build(CodeCache* cache, Bus* bus, u32 pc,
                                     CachedBlock* block, bool resident,
                                     u32 const* watch_pc, iz watch_count) {
  compiled_list_remove(cache, block);
  if (block->jit_span_rx != nullptr && cache->jit != nullptr &&
      cache->jit->retire != nullptr) {
    cache->jit->retire(cache->jit->ctx, block->jit_span_rx);
  }
  block->jit_span_rx = nullptr;
  block->pc = pc;
  block->generation = bus->code_generation;
  block->map_generation = bus->map_generation;
  block->slot_index = BLOCK_NO_SLOT;
  block->side_exit_count = 0;
  block->flags = (u8)((cache->trace ? BLOCK_FLAG_TRACE : 0u) |
                      (resident && (block->flags & BLOCK_FLAG_RESIDENT) != 0
                           ? BLOCK_FLAG_RESIDENT
                           : 0u));
  block->count = 0;
  block->jit_entry = nullptr;
  block->jit_chain_entry = nullptr;
  block->jit_body_entry = nullptr;
  block->jit_next_pc = 0;
  block->jit_next_pc2 = 0;
  block->jit_next_block = nullptr;
  block->jit_next_block2 = nullptr;
  block->chain_block = nullptr;
  block->hot = 0;
  block->jit_state = JitState::None;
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

    bus->fault = false;
    u32 inst = bus_fetch32(bus, addr);
    if (bus->fault) {
      bus->fault = false;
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
      addr += 4;
      continue;
    }

    // Reserve room for the delay slot. If it is not fetchable, stop before
    // the branch instead of building a block the runner cannot complete.
    if (n >= BLOCK_MAX_OPS) {
      n--;
      break;
    }
    u32 slot_addr = addr + 4;
    if (watch_contains(watch_pc, watch_count, slot_addr) ||
        !fetchable(slot_addr)) {
      n--;
      break;
    }

    bus->fault = false;
    u32 slot_inst = bus_fetch32(bus, slot_addr);
    if (bus->fault) {
      bus->fault = false;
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
        cache->trace && slot_inst == 0 && n + 1 < BLOCK_MAX_OPS &&
        block->side_exit_count < 4 &&
        (op.id == BlockOp::Beq || op.id == BlockOp::Bne ||
         op.id == BlockOp::Blez || op.id == BlockOp::Bgtz) &&
        op.aux != slot_addr + 4;
    if (trace_branch) {
      slot.flags |= BLOCK_OP_SIDE_EXIT;
    }

    mem_copy(&block->ops[n], &slot, (iz)sizeof(CachedOp));
    block->words[n] = slot_inst;
    n++;
    if (trace_branch) {
      block->side_exit_count++;
      addr = slot_addr + 4;
      continue;
    }
    block->slot_index = (u8)(n - 1);
    break;
  }

  // A load whose successor neither reads nor overwrites its destination can
  // commit immediately. A successor that writes the destination cancels the
  // load; a successor that reads it keeps the documented delay.
  assign_load_modes(block->ops, (u32)n);

  if (block->slot_index != BLOCK_NO_SLOT && block->slot_index > 0) {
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
  if (!resident) {
    block_insert(cache, block, pc);
  }
  if (bus_fetch_is_ram(bus, pc) || bus_fetch_is_low_ram(bus, pc)) {
    for (u32 i = 0; i < (u32)n; i++) {
      u32 const paddr = (pc + 4u * i) & (BUS_RAM_SIZE - 1u);
      u32 const word = paddr >> 2;
      cache->ram_code_bits[word >> 3] |= (u8)(1u << (word & 7u));
    }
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
  cache->ram_code_bits = push_array_no_zero(arena, u8, BUS_RAM_SIZE / 32);
  mem_zero(cache->ram_code_bits, (iz)(BUS_RAM_SIZE / 32));
  cache->compiled_blocks =
      push_array_no_zero(arena, u16, BLOCK_CACHE_BLOCKS);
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
  for (u8 i = 0; i < block->count; i++) {
    bus->fault = false;
    u32 inst = bus_fetch32(bus, block->pc + 4u * i);
    if (bus->fault || inst != block->words[i]) {
      bus->fault = false;
      return false;
    }
  }
  bus->fault = false;
  return true;
}

void code_cache_note_dma_ram_write(CodeCache* cache, Bus* bus, u32 address) {
  DCHECK(cache);
  DCHECK(bus);
  DCHECK(cache->ram_code_bits);
  u32 const word = (address & (BUS_RAM_SIZE - 1u)) >> 2;
  if ((cache->ram_code_bits[word >> 3] & (u8)(1u << (word & 7u))) == 0) {
    return;
  }
  bus->code_generation++;
  bus->immediate = true;
}

void code_cache_note_dma_ram_range(CodeCache* cache, Bus* bus, u32 address,
                                   u32 words) {
  DCHECK(cache);
  DCHECK(bus);
  DCHECK(cache->ram_code_bits);
  if (words == 0) {
    return;
  }
  // Callers pass a contiguous physical-RAM run, so the covered bits are a
  // single span within ram_code_bits.
  u32 const first_word = (address & (BUS_RAM_SIZE - 1u)) >> 2;
  u32 const last_word = first_word + words;
  u8 const* bits = cache->ram_code_bits;
  for (u32 word = first_word; word < last_word;) {
    u32 const bit_offset = word & 7u;
    u32 const remaining = last_word - word;
    u32 const byte_bits = 8u - bit_offset;
    u32 const bit_count = remaining < byte_bits ? remaining : byte_bits;
    u8 const mask = (u8)(((1u << bit_count) - 1u) << bit_offset);
    if ((bits[word >> 3] & mask) != 0) {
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
  u32 const word = (address & (BUS_LOW_RAM_SIZE - 1u)) >> 2;
  if ((cache->ram_code_bits[word >> 3] & (u8)(1u << (word & 7u))) != 0) {
    bus->code_generation++;
  }
  for (u32 i = 0; i < cache->block_count; i++) {
    CachedBlock* block = &cache->blocks[i];
    if ((block->flags & BLOCK_FLAG_LOW_RAM) != 0) {
      block->jit_chain_entry = nullptr;
    }
  }
}

CachedBlock* code_cache_lookup(CodeCache* cache, Bus* bus, u32 pc,
                               u32 const* watch_pc, iz watch_count) {
  DCHECK(cache);
  DCHECK(cache->blocks);
  DCHECK(bus);

  CachedBlock* block = block_find(cache, pc);
  if (block != nullptr) {
    bool const trace_match =
        ((block->flags & BLOCK_FLAG_TRACE) != 0) == cache->trace;
    if (block->map_generation == bus->map_generation && block->count > 0 &&
        trace_match) {
      bool stale = block->generation != bus->code_generation;
      if (!stale && (block->flags & BLOCK_FLAG_LOW_RAM) != 0) {
        if (bus->low_ram_protected && !bus->low_ram_dirty) {
          // Protected low-RAM views fault before any store can change the
          // cached instruction words, so no per-lookup comparison is needed.
          return block;
        }
        // Kernel-patched low RAM can change without a guest cache flush.
        // Compare the cached words directly against the RAM backing; a block
        // never crosses the 64 KiB low-RAM boundary.
        u32 const offset = pc & (BUS_LOW_RAM_SIZE - 1u);
        DCHECK(offset + (u32)block->count * 4u <= BUS_LOW_RAM_SIZE);
        if (memcmp(bus->ram + offset, block->words,
                   (iz)block->count * (iz)sizeof(u32)) == 0) {
          return block;
        }
        block->count = 0;
        return code_cache_build(cache, bus, pc, block, true, watch_pc,
                                watch_count);
      } else if (!stale) {
        return block;
      }
      if (block->count > 0) {
        if (code_cache_words_match(block, bus)) {
          block->generation = bus->code_generation;
          return block;
        }
        block->count = 0;
      }
    }
    return code_cache_build(cache, bus, pc, block, true, watch_pc, watch_count);
  }

  CachedBlock* fresh = block_alloc(cache);
  if (fresh == nullptr) {
    return nullptr;
  }
  return code_cache_build(cache, bus, pc, fresh, false, watch_pc, watch_count);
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
    if (!trace || side_exits >= 4 || block->words[i + 1] != 0 ||
        i + 2 >= BLOCK_MAX_OPS) {
      continue;
    }
    BlockOp id = (BlockOp)out_ops[i].id;
    if ((id != BlockOp::Beq && id != BlockOp::Bne && id != BlockOp::Blez &&
         id != BlockOp::Bgtz) ||
        out_ops[i].aux == block->pc + 4u * i + 8u) {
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
  if (block->hot < BLOCK_JIT_HOT_THRESHOLD) {
    return false;
  }
  block->jit_entry = cache->jit->compile(cache->jit->ctx, bus, block);
  block->jit_state = block->jit_entry ? JitState::Compiled : JitState::Rejected;
  if (block->jit_entry != nullptr) {
    compiled_list_add(cache, block);
  }
  return block->jit_entry != nullptr;
}
