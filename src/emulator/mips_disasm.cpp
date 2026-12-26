#include "mips_disasm.h"

#include "mips_constants.h"

#include <cstdio>

static char const* const REGS[32] = {
    "$zero", "$at", "$v0", "$v1", "$a0", "$a1", "$a2", "$a3",
    "$t0",   "$t1", "$t2", "$t3", "$t4", "$t5", "$t6", "$t7",
    "$s0",   "$s1", "$s2", "$s3", "$s4", "$s5", "$s6", "$s7",
    "$t8",   "$t9", "$k0", "$k1", "$gp", "$sp", "$fp", "$ra",
};

static char const* reg_name(u32 reg) { return REGS[reg & INST_REG_MASK]; }
static u32 opcode(u32 word) { return word >> INST_OPCODE_SHIFT; }
static u32 funct(u32 word) { return word & INST_FUNCT_MASK; }
static u32 imm16(u32 word) { return word & INST_IMM_MASK; }
static s32 imm_se_signed(u32 word) {
  return (s32)(s16)(word & INST_IMM_MASK);
}
static u32 imm_se(u32 word) { return (u32)imm_se_signed(word); }
static u32 rs(u32 word) { return (word >> INST_RS_SHIFT) & INST_REG_MASK; }
static u32 rt(u32 word) { return (word >> INST_RT_SHIFT) & INST_REG_MASK; }
static u32 rd(u32 word) { return (word >> INST_RD_SHIFT) & INST_REG_MASK; }
static u32 sa(u32 word) { return (word >> INST_SA_SHIFT) & INST_REG_MASK; }
static u32 target(u32 pc, u32 word) {
  return ((pc + INST_BYTES) & INST_JUMP_PAGE_MASK) |
         ((word & INST_TARGET_MASK) << 2);
}
static u32 branch_addr(u32 pc, u32 word) {
  return pc + INST_BYTES + (imm_se(word) << 2);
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

static void fmt_li(char* out, iz cap, u32 reg, s32 imm) {
  fmt(out, cap, "li %s, %d", reg_name(reg), imm);
}

static void fmt_addi_like(char* out, iz cap, char const* op, u32 word) {
  if (rs(word) == 0) {
    fmt_li(out, cap, rt(word), imm_se_signed(word));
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
    case SPECIAL_SLL:
      if (rs(word) != 0) {
        fmt(out, cap, ".word 0x%08X", word);
      } else if (rd(word) == 0 && rt(word) == 0 && sa(word) == 0) {
        fmt(out, cap, "nop");
      } else {
        fmt(out, cap, "sll %s, %s, %u", reg_name(rd(word)), reg_name(rt(word)),
            sa(word));
      }
      return;
    case SPECIAL_SRL:
      fmt3(out, cap, "srl", rd(word), rt(word), sa(word));
      return;
    case SPECIAL_SRA:
      fmt3(out, cap, "sra", rd(word), rt(word), sa(word));
      return;
    case SPECIAL_SLLV:
      fmt3(out, cap, "sllv", rd(word), rt(word), rs(word));
      return;
    case SPECIAL_SRLV:
      fmt3(out, cap, "srlv", rd(word), rt(word), rs(word));
      return;
    case SPECIAL_SRAV:
      fmt3(out, cap, "srav", rd(word), rt(word), rs(word));
      return;
    case SPECIAL_JR:
      fmt1(out, cap, "jr", rs(word));
      return;
    case SPECIAL_JALR:
      fmt(out, cap, "jalr %s, %s", reg_name(rd(word)), reg_name(rs(word)));
      return;
    case SPECIAL_SYSCALL:
      fmt(out, cap, "syscall 0x%X", (word >> INST_CODE20_SHIFT) & INST_CODE20_MASK);
      return;
    case SPECIAL_BREAK:
      fmt(out, cap, "break 0x%X", (word >> INST_CODE20_SHIFT) & INST_CODE20_MASK);
      return;
    case SPECIAL_MFHI:
      fmt1(out, cap, "mfhi", rd(word));
      return;
    case SPECIAL_MTHI:
      fmt1(out, cap, "mthi", rs(word));
      return;
    case SPECIAL_MFLO:
      fmt1(out, cap, "mflo", rd(word));
      return;
    case SPECIAL_MTLO:
      fmt1(out, cap, "mtlo", rs(word));
      return;
    case SPECIAL_MULT:
      fmt2(out, cap, "mult", rs(word), rt(word));
      return;
    case SPECIAL_MULTU:
      fmt2(out, cap, "multu", rs(word), rt(word));
      return;
    case SPECIAL_DIV:
      fmt2(out, cap, "div", rs(word), rt(word));
      return;
    case SPECIAL_DIVU:
      fmt2(out, cap, "divu", rs(word), rt(word));
      return;
    case SPECIAL_ADD:
      fmt3(out, cap, "add", rd(word), rs(word), rt(word));
      return;
    case SPECIAL_ADDU:
      fmt_binary_or_move(out, cap, "addu", word);
      return;
    case SPECIAL_SUB:
      fmt3(out, cap, "sub", rd(word), rs(word), rt(word));
      return;
    case SPECIAL_SUBU:
      fmt3(out, cap, "subu", rd(word), rs(word), rt(word));
      return;
    case SPECIAL_AND:
      fmt3(out, cap, "and", rd(word), rs(word), rt(word));
      return;
    case SPECIAL_OR:
      fmt_binary_or_move(out, cap, "or", word);
      return;
    case SPECIAL_XOR:
      fmt3(out, cap, "xor", rd(word), rs(word), rt(word));
      return;
    case SPECIAL_NOR:
      fmt3(out, cap, "nor", rd(word), rs(word), rt(word));
      return;
    case SPECIAL_SLT:
      fmt3(out, cap, "slt", rd(word), rs(word), rt(word));
      return;
    case SPECIAL_SLTU:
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
    if (rs(word) == COP0_RS_MFC0) {
      fmt(out, cap, "mfc0 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP0_RS_MTC0) {
      fmt(out, cap, "mtc0 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP0_RS_BC0) {
      fmt_target(out, cap, (rt(word) & 1u) == 0 ? "bc0f" : "bc0t",
                 branch_addr(pc, word));
    } else if (rs(word) == COP0_RS_CO &&
               funct(word) == COP0_FUNCT_RFE) {
      fmt(out, cap, "rfe");
    } else {
      break;
    }
    return;
  case OP_COP1:
    if (rs(word) == COP_RS_MFC) {
      fmt(out, cap, "mfc1 %s, $%u", reg_name(rt(word)), rd(word));
      return;
    }
    break;
  case OP_COP2:
    if (rs(word) == COP2_RS_MFC2) {
      fmt(out, cap, "mfc2 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP2_RS_CFC2) {
      fmt(out, cap, "cfc2 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP2_RS_MTC2) {
      fmt(out, cap, "mtc2 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP2_RS_CTC2) {
      fmt(out, cap, "ctc2 %s, $%u", reg_name(rt(word)), rd(word));
    } else if (rs(word) == COP2_RS_BC2) {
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
