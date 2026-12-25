#include "mips_disasm.h"

#include <cstdio>

static char const* const REGS[32] = {
    "$zero", "$at", "$v0", "$v1", "$a0", "$a1", "$a2", "$a3",
    "$t0",   "$t1", "$t2", "$t3", "$t4", "$t5", "$t6", "$t7",
    "$s0",   "$s1", "$s2", "$s3", "$s4", "$s5", "$s6", "$s7",
    "$t8",   "$t9", "$k0", "$k1", "$gp", "$sp", "$fp", "$ra",
};

enum : u32 {
  REG_FIELD_MASK = 31u,
  IMM16_MASK = 0xFFFFu,
  FUNCT_MASK = 0x3Fu,
  JUMP_TARGET_MASK = 0x03FFFFFFu,
  JUMP_PAGE_MASK = 0xF0000000u,
  CODE20_MASK = 0xFFFFFu,
  CODE20_SHIFT = 6u,
  INSTRUCTION_SIZE = 4u,
};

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
  OP_LWC2 = 0x32,
  OP_SWC2 = 0x3A,
};

enum : u32 {
  FUNCT_SLL = 0x00,
  FUNCT_SRL = 0x02,
  FUNCT_SRA = 0x03,
  FUNCT_SLLV = 0x04,
  FUNCT_SRLV = 0x06,
  FUNCT_SRAV = 0x07,
  FUNCT_JR = 0x08,
  FUNCT_JALR = 0x09,
  FUNCT_SYSCALL = 0x0C,
  FUNCT_BREAK = 0x0D,
  FUNCT_MFHI = 0x10,
  FUNCT_MTHI = 0x11,
  FUNCT_MFLO = 0x12,
  FUNCT_MTLO = 0x13,
  FUNCT_MULT = 0x18,
  FUNCT_MULTU = 0x19,
  FUNCT_DIV = 0x1A,
  FUNCT_DIVU = 0x1B,
  FUNCT_ADD = 0x20,
  FUNCT_ADDU = 0x21,
  FUNCT_SUB = 0x22,
  FUNCT_SUBU = 0x23,
  FUNCT_AND = 0x24,
  FUNCT_OR = 0x25,
  FUNCT_XOR = 0x26,
  FUNCT_NOR = 0x27,
  FUNCT_SLT = 0x2A,
  FUNCT_SLTU = 0x2B,
};

enum : u32 {
  REGIMM_BLTZ = 0x00,
  REGIMM_BGEZ = 0x01,
  REGIMM_BLTZAL = 0x10,
  REGIMM_BGEZAL = 0x11,
};

enum : u32 {
  COP0_MFC0 = 0x00,
  COP0_MTC0 = 0x04,
  COP0_BC0 = 0x08,
  COP0_RFE = 0x10,
  COP0_FUNCT_RFE = 0x10,
};

enum : u32 {
  COP1_MFC1 = 0x00,
};

enum : u32 {
  COP2_MFC2 = 0x00,
  COP2_CFC2 = 0x02,
  COP2_MTC2 = 0x04,
  COP2_CTC2 = 0x06,
  COP2_BC2 = 0x08,
};

static char const* reg_name(u32 reg) { return REGS[reg & REG_FIELD_MASK]; }
static u32 opcode(u32 word) { return word >> 26; }
static u32 funct(u32 word) { return word & FUNCT_MASK; }
static u32 imm16(u32 word) { return word & IMM16_MASK; }
static s32 imm_se_signed(u32 word) { return (s32)(s16)(word & IMM16_MASK); }
static u32 imm_se(u32 word) { return (u32)imm_se_signed(word); }
static u32 rs(u32 word) { return (word >> 21) & REG_FIELD_MASK; }
static u32 rt(u32 word) { return (word >> 16) & REG_FIELD_MASK; }
static u32 rd(u32 word) { return (word >> 11) & REG_FIELD_MASK; }
static u32 sa(u32 word) { return (word >> 6) & REG_FIELD_MASK; }
static u32 target(u32 pc, u32 word) {
  return ((pc + INSTRUCTION_SIZE) & JUMP_PAGE_MASK) |
         ((word & JUMP_TARGET_MASK) << 2);
}
static u32 branch_addr(u32 pc, u32 word) {
  return pc + INSTRUCTION_SIZE + (imm_se(word) << 2);
}

template <typename... Args>
static void fmt(char* out, iz cap, char const* format, Args... args) {
  std::snprintf(out, (size_t)cap, format, args...);
}

static void fmt1(char* out, iz cap, char const* op, u32 a) {
  fmt(out, cap, "%s %s", op, reg_name(a));
}

static void fmt2(char* out, iz cap, char const* op, u32 a, u32 b) {
  fmt(out, cap, "%s %s, %s", op, reg_name(a), reg_name(b));
}

static void fmt3(char* out, iz cap, char const* op, u32 a, u32 b, u32 c) {
  fmt(out, cap, "%s %s, %s, %s", op, reg_name(a), reg_name(b), reg_name(c));
}

static void fmt_imm(char* out, iz cap, char const* op, u32 a, u32 b, u32 imm) {
  fmt(out, cap, "%s %s, %s, 0x%X", op, reg_name(a), reg_name(b), imm);
}

static void fmt_offset(char* out, iz cap, char const* op, u32 reg, s32 offset,
                       u32 base) {
  fmt(out, cap, "%s %s, %d(%s)", op, reg_name(reg), offset, reg_name(base));
}

static void fmt_offset_word(char* out, iz cap, char const* op, u32 word) {
  fmt_offset(out, cap, op, rt(word), imm_se_signed(word), rs(word));
}

static void fmt_branch(char* out, iz cap, char const* op, u32 a, u32 b,
                       u32 address) {
  fmt(out, cap, "%s %s, %s, 0x%08X", op, reg_name(a), reg_name(b), address);
}

static void fmt_target(char* out, iz cap, char const* op, u32 address) {
  fmt(out, cap, "%s 0x%08X", op, address);
}

static void fmt_li(char* out, iz cap, u32 reg, u32 imm) {
  fmt(out, cap, "li %s, 0x%X", reg_name(reg), imm);
}

static void fmt_addi_like(char* out, iz cap, char const* op, u32 word) {
  if (rs(word) == 0) {
    fmt_li(out, cap, rt(word), imm16(word));
  } else {
    fmt_imm(out, cap, op, rt(word), rs(word), imm_se(word));
  }
}

static void fmt_binary_or_move(char* out, iz cap, char const* op, u32 word) {
  if (rt(word) == 0) {
    fmt2(out, cap, "move", rd(word), rs(word));
  } else {
    fmt3(out, cap, op, rd(word), rs(word), rt(word));
  }
}

void mips_disasm_word(u32 pc, u32 word, char* out, iz cap) {
  CHECK(out);
  CHECK(cap > 0);
  if (word == 0) {
    fmt(out, cap, "nop");
    return;
  }
  switch (opcode(word)) {
  case OP_SPECIAL:
    switch (funct(word)) {
    case FUNCT_SLL:
      if (rd(word) == 0 && rt(word) == 0 && sa(word) == 0)
        fmt(out, cap, "nop");
      else
        fmt(out, cap, "sll %s, %s, %u", reg_name(rd(word)), reg_name(rt(word)),
            sa(word));
      return;
    case FUNCT_SRL:
      fmt3(out, cap, "srl", rd(word), rt(word), sa(word));
      return;
    case FUNCT_SRA:
      fmt3(out, cap, "sra", rd(word), rt(word), sa(word));
      return;
    case FUNCT_SLLV:
      fmt3(out, cap, "sllv", rd(word), rt(word), rs(word));
      return;
    case FUNCT_SRLV:
      fmt3(out, cap, "srlv", rd(word), rt(word), rs(word));
      return;
    case FUNCT_SRAV:
      fmt3(out, cap, "srav", rd(word), rt(word), rs(word));
      return;
    case FUNCT_JR:
      fmt1(out, cap, "jr", rs(word));
      return;
    case FUNCT_JALR:
      fmt(out, cap, "jalr %s, %s", reg_name(rd(word)), reg_name(rs(word)));
      return;
    case FUNCT_SYSCALL:
      fmt(out, cap, "syscall 0x%X", (word >> CODE20_SHIFT) & CODE20_MASK);
      return;
    case FUNCT_BREAK:
      fmt(out, cap, "break 0x%X", (word >> CODE20_SHIFT) & CODE20_MASK);
      return;
    case FUNCT_MFHI:
      fmt1(out, cap, "mfhi", rd(word));
      return;
    case FUNCT_MTHI:
      fmt1(out, cap, "mthi", rs(word));
      return;
    case FUNCT_MFLO:
      fmt1(out, cap, "mflo", rd(word));
      return;
    case FUNCT_MTLO:
      fmt1(out, cap, "mtlo", rs(word));
      return;
    case FUNCT_MULT:
      fmt2(out, cap, "mult", rs(word), rt(word));
      return;
    case FUNCT_MULTU:
      fmt2(out, cap, "multu", rs(word), rt(word));
      return;
    case FUNCT_DIV:
      fmt2(out, cap, "div", rs(word), rt(word));
      return;
    case FUNCT_DIVU:
      fmt2(out, cap, "divu", rs(word), rt(word));
      return;
    case FUNCT_ADD:
      fmt3(out, cap, "add", rd(word), rs(word), rt(word));
      return;
    case FUNCT_ADDU:
      fmt_binary_or_move(out, cap, "addu", word);
      return;
    case FUNCT_SUB:
      fmt3(out, cap, "sub", rd(word), rs(word), rt(word));
      return;
    case FUNCT_SUBU:
      fmt3(out, cap, "subu", rd(word), rs(word), rt(word));
      return;
    case FUNCT_AND:
      fmt3(out, cap, "and", rd(word), rs(word), rt(word));
      return;
    case FUNCT_OR:
      fmt_binary_or_move(out, cap, "or", word);
      return;
    case FUNCT_XOR:
      fmt3(out, cap, "xor", rd(word), rs(word), rt(word));
      return;
    case FUNCT_NOR:
      fmt3(out, cap, "nor", rd(word), rs(word), rt(word));
      return;
    case FUNCT_SLT:
      fmt3(out, cap, "slt", rd(word), rs(word), rt(word));
      return;
    case FUNCT_SLTU:
      fmt3(out, cap, "sltu", rd(word), rs(word), rt(word));
      return;
    default:
      break;
    }
    break;
  case OP_REGIMM: {
    u32 addr = branch_addr(pc, word);
    switch (rt(word)) {
    case REGIMM_BLTZ:
      fmt_branch(out, cap, "bltz", rs(word), 0, addr);
      return;
    case REGIMM_BGEZ:
      fmt_branch(out, cap, "bgez", rs(word), 0, addr);
      return;
    case REGIMM_BLTZAL:
      fmt_branch(out, cap, "bltzal", rs(word), 0, addr);
      return;
    case REGIMM_BGEZAL:
      fmt_branch(out, cap, "bgezal", rs(word), 0, addr);
      return;
    default:
      break;
    }
    break;
  }
  case OP_J:
    fmt_target(out, cap, "j", target(pc, word));
    return;
  case OP_JAL:
    fmt_target(out, cap, "jal", target(pc, word));
    return;
  case OP_BEQ:
    if (rs(word) == 0 && rt(word) == 0) {
      fmt_target(out, cap, "b", branch_addr(pc, word));
    } else {
      fmt_branch(out, cap, "beq", rs(word), rt(word), branch_addr(pc, word));
    }
    return;
  case OP_BNE:
    fmt_branch(out, cap, "bne", rs(word), rt(word), branch_addr(pc, word));
    return;
  case OP_BLEZ:
    fmt_branch(out, cap, "blez", rs(word), 0, branch_addr(pc, word));
    return;
  case OP_BGTZ:
    fmt_branch(out, cap, "bgtz", rs(word), 0, branch_addr(pc, word));
    return;
  case OP_ADDI:
    fmt_addi_like(out, cap, "addi", word);
    return;
  case OP_ADDIU:
    fmt_addi_like(out, cap, "addiu", word);
    return;
  case OP_SLTI:
    fmt_imm(out, cap, "slti", rt(word), rs(word), imm_se(word));
    return;
  case OP_SLTIU:
    fmt_imm(out, cap, "sltiu", rt(word), rs(word), imm_se(word));
    return;
  case OP_ANDI:
    fmt_imm(out, cap, "andi", rt(word), rs(word), imm16(word));
    return;
  case OP_ORI:
    fmt_imm(out, cap, "ori", rt(word), rs(word), imm16(word));
    return;
  case OP_XORI:
    fmt_imm(out, cap, "xori", rt(word), rs(word), imm16(word));
    return;
  case OP_LUI:
    fmt(out, cap, "lui %s, 0x%X", reg_name(rt(word)), imm16(word));
    return;
  case OP_COP0:
    if (rs(word) == COP0_MFC0) {
      fmt(out, cap, "mfc0 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP0_MTC0) {
      fmt(out, cap, "mtc0 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP0_BC0) {
      fmt_target(out, cap, (rt(word) & 1u) == 0 ? "bc0f" : "bc0t",
                 branch_addr(pc, word));
    } else if (rs(word) == COP0_RFE &&
               funct(word) == COP0_FUNCT_RFE) {
      fmt(out, cap, "rfe");
    } else {
      break;
    }
    return;
  case OP_COP1:
    if (rs(word) == COP1_MFC1) {
      fmt(out, cap, "mfc1 %s, $%u", reg_name(rt(word)), rd(word));
      return;
    }
    break;
  case OP_COP2:
    if (rs(word) == COP2_MFC2) {
      fmt(out, cap, "mfc2 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP2_CFC2) {
      fmt(out, cap, "cfc2 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP2_MTC2) {
      fmt(out, cap, "mtc2 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP2_CTC2) {
      fmt(out, cap, "ctc2 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP2_BC2) {
      fmt_target(out, cap, (rt(word) & 1u) == 0 ? "bc2f" : "bc2t",
                 branch_addr(pc, word));
    } else {
      fmt(out, cap, "gte 0x%08X", word);
    }
    return;
  case OP_LB:
    fmt_offset_word(out, cap, "lb", word);
    return;
  case OP_LH:
    fmt_offset_word(out, cap, "lh", word);
    return;
  case OP_LWL:
    fmt_offset_word(out, cap, "lwl", word);
    return;
  case OP_LW:
    fmt_offset_word(out, cap, "lw", word);
    return;
  case OP_LBU:
    fmt_offset_word(out, cap, "lbu", word);
    return;
  case OP_LHU:
    fmt_offset_word(out, cap, "lhu", word);
    return;
  case OP_LWR:
    fmt_offset_word(out, cap, "lwr", word);
    return;
  case OP_SB:
    fmt_offset_word(out, cap, "sb", word);
    return;
  case OP_SH:
    fmt_offset_word(out, cap, "sh", word);
    return;
  case OP_SWL:
    fmt_offset_word(out, cap, "swl", word);
    return;
  case OP_SW:
    fmt_offset_word(out, cap, "sw", word);
    return;
  case OP_SWR:
    fmt_offset_word(out, cap, "swr", word);
    return;
  case OP_LWC2:
    fmt_offset_word(out, cap, "lwc2", word);
    return;
  case OP_SWC2:
    fmt_offset_word(out, cap, "swc2", word);
    return;
  default:
    break;
  }
  fmt(out, cap, ".word 0x%08X", word);
}
