#include "mips_disasm.h"

#include <cstdio>

static char const* REGS[32] = {
    "$zero", "$at", "$v0", "$v1", "$a0", "$a1", "$a2", "$a3",
    "$t0",   "$t1", "$t2", "$t3", "$t4", "$t5", "$t6", "$t7",
    "$s0",   "$s1", "$s2", "$s3", "$s4", "$s5", "$s6", "$s7",
    "$t8",   "$t9", "$k0", "$k1", "$gp", "$sp", "$fp", "$ra",
};

static u32 imm16(u32 word) { return word & 0xFFFFu; }
static u32 imm_se(u32 word) { return (u32)(s32)(s16)(word & 0xFFFFu); }
static u32 rs(u32 word) { return (word >> 21) & 31u; }
static u32 rt(u32 word) { return (word >> 16) & 31u; }
static u32 rd(u32 word) { return (word >> 11) & 31u; }
static u32 sa(u32 word) { return (word >> 6) & 31u; }
static u32 target(u32 pc, u32 word) {
  return ((pc + 4u) & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2);
}
static u32 branch_addr(u32 pc, u32 word) {
  return pc + 4u + (imm_se(word) << 2);
}

static void fmt(char* out, iz cap, char const* text) {
  std::snprintf(out, (size_t)cap, "%s", text);
}

static void fmt1(char* out, iz cap, char const* op, u32 a) {
  std::snprintf(out, (size_t)cap, "%s %s", op, REGS[a & 31u]);
}

static void fmt2(char* out, iz cap, char const* op, u32 a, u32 b) {
  std::snprintf(out, (size_t)cap, "%s %s, %s", op, REGS[a & 31u],
                REGS[b & 31u]);
}

static void fmt3(char* out, iz cap, char const* op, u32 a, u32 b, u32 c) {
  std::snprintf(out, (size_t)cap, "%s %s, %s, %s", op, REGS[a & 31u],
                REGS[b & 31u], REGS[c & 31u]);
}

static void fmt_imm(char* out, iz cap, char const* op, u32 a, u32 b, u32 imm) {
  std::snprintf(out, (size_t)cap, "%s %s, %s, 0x%X", op, REGS[a & 31u],
                REGS[b & 31u], imm);
}

static void fmt_offset(char* out, iz cap, char const* op, u32 reg, s32 offset,
                       u32 base) {
  std::snprintf(out, (size_t)cap, "%s %s, %d(%s)", op, REGS[reg & 31u], offset,
                REGS[base & 31u]);
}

static void fmt_branch(char* out, iz cap, char const* op, u32 a, u32 b,
                       u32 address) {
  std::snprintf(out, (size_t)cap, "%s %s, %s, 0x%08X", op, REGS[a & 31u],
                REGS[b & 31u], address);
}

static void fmt_li(char* out, iz cap, u32 reg, u32 imm) {
  std::snprintf(out, (size_t)cap, "li %s, 0x%X", REGS[reg & 31u], imm);
}

void mips_disasm_word(u32 pc, u32 word, char* out, iz cap) {
  CHECK(out);
  CHECK(cap > 0);
  if (word == 0) {
    fmt(out, cap, "nop");
    return;
  }
  u32 op = word >> 26;
  switch (op) {
  case 0x00:
    switch (word & 0x3Fu) {
    case 0x00:
      if (rd(word) == 0 && rt(word) == 0 && sa(word) == 0)
        fmt(out, cap, "nop");
      else
        std::snprintf(out, (size_t)cap, "sll %s, %s, %u", REGS[rd(word)],
                      REGS[rt(word)], sa(word));
      return;
    case 0x02:
      fmt3(out, cap, "srl", rd(word), rt(word), sa(word));
      return;
    case 0x03:
      fmt3(out, cap, "sra", rd(word), rt(word), sa(word));
      return;
    case 0x04:
      fmt3(out, cap, "sllv", rd(word), rt(word), rs(word));
      return;
    case 0x06:
      fmt3(out, cap, "srlv", rd(word), rt(word), rs(word));
      return;
    case 0x07:
      fmt3(out, cap, "srav", rd(word), rt(word), rs(word));
      return;
    case 0x08:
      fmt1(out, cap, "jr", rs(word));
      return;
    case 0x09:
      std::snprintf(out, (size_t)cap, "jalr %s, %s", REGS[rd(word)],
                    REGS[rs(word)]);
      return;
    case 0x0C:
      std::snprintf(out, (size_t)cap, "syscall 0x%X", (word >> 6) & 0xFFFFFu);
      return;
    case 0x0D:
      std::snprintf(out, (size_t)cap, "break 0x%X", (word >> 6) & 0xFFFFFu);
      return;
    case 0x10:
      fmt1(out, cap, "mfhi", rd(word));
      return;
    case 0x11:
      fmt1(out, cap, "mthi", rs(word));
      return;
    case 0x12:
      fmt1(out, cap, "mflo", rd(word));
      return;
    case 0x13:
      fmt1(out, cap, "mtlo", rs(word));
      return;
    case 0x18:
      fmt2(out, cap, "mult", rs(word), rt(word));
      return;
    case 0x19:
      fmt2(out, cap, "multu", rs(word), rt(word));
      return;
    case 0x1A:
      fmt2(out, cap, "div", rs(word), rt(word));
      return;
    case 0x1B:
      fmt2(out, cap, "divu", rs(word), rt(word));
      return;
    case 0x20:
      fmt3(out, cap, "add", rd(word), rs(word), rt(word));
      return;
    case 0x21:
      if (rt(word) == 0)
        fmt2(out, cap, "move", rd(word), rs(word));
      else
        fmt3(out, cap, "addu", rd(word), rs(word), rt(word));
      return;
    case 0x22:
      fmt3(out, cap, "sub", rd(word), rs(word), rt(word));
      return;
    case 0x23:
      fmt3(out, cap, "subu", rd(word), rs(word), rt(word));
      return;
    case 0x24:
      fmt3(out, cap, "and", rd(word), rs(word), rt(word));
      return;
    case 0x25:
      if (rt(word) == 0)
        fmt2(out, cap, "move", rd(word), rs(word));
      else
        fmt3(out, cap, "or", rd(word), rs(word), rt(word));
      return;
    case 0x26:
      fmt3(out, cap, "xor", rd(word), rs(word), rt(word));
      return;
    case 0x27:
      fmt3(out, cap, "nor", rd(word), rs(word), rt(word));
      return;
    case 0x2A:
      fmt3(out, cap, "slt", rd(word), rs(word), rt(word));
      return;
    case 0x2B:
      fmt3(out, cap, "sltu", rd(word), rs(word), rt(word));
      return;
    default:
      break;
    }
    break;
  case 0x01: {
    u32 addr = branch_addr(pc, word);
    switch (rt(word)) {
    case 0x00:
      fmt_branch(out, cap, "bltz", rs(word), 0, addr);
      return;
    case 0x01:
      fmt_branch(out, cap, "bgez", rs(word), 0, addr);
      return;
    case 0x10:
      fmt_branch(out, cap, "bltzal", rs(word), 0, addr);
      return;
    case 0x11:
      fmt_branch(out, cap, "bgezal", rs(word), 0, addr);
      return;
    default:
      break;
    }
    break;
  }
  case 0x02:
    std::snprintf(out, (size_t)cap, "j 0x%08X", target(pc, word));
    return;
  case 0x03:
    std::snprintf(out, (size_t)cap, "jal 0x%08X", target(pc, word));
    return;
  case 0x04:
    if (rs(word) == 0 && rt(word) == 0) {
      std::snprintf(out, (size_t)cap, "b 0x%08X", branch_addr(pc, word));
    } else {
      fmt_branch(out, cap, "beq", rs(word), rt(word), branch_addr(pc, word));
    }
    return;
  case 0x05:
    fmt_branch(out, cap, "bne", rs(word), rt(word), branch_addr(pc, word));
    return;
  case 0x06:
    fmt_branch(out, cap, "blez", rs(word), 0, branch_addr(pc, word));
    return;
  case 0x07:
    fmt_branch(out, cap, "bgtz", rs(word), 0, branch_addr(pc, word));
    return;
  case 0x08:
    if (rs(word) == 0)
      fmt_li(out, cap, rt(word), imm16(word));
    else
      fmt_imm(out, cap, "addi", rt(word), rs(word), imm_se(word));
    return;
  case 0x09:
    if (rs(word) == 0)
      fmt_li(out, cap, rt(word), imm16(word));
    else
      fmt_imm(out, cap, "addiu", rt(word), rs(word), imm_se(word));
    return;
  case 0x0A:
    fmt_imm(out, cap, "slti", rt(word), rs(word), imm_se(word));
    return;
  case 0x0B:
    fmt_imm(out, cap, "sltiu", rt(word), rs(word), imm_se(word));
    return;
  case 0x0C:
    fmt_imm(out, cap, "andi", rt(word), rs(word), imm16(word));
    return;
  case 0x0D:
    fmt_imm(out, cap, "ori", rt(word), rs(word), imm16(word));
    return;
  case 0x0E:
    fmt_imm(out, cap, "xori", rt(word), rs(word), imm16(word));
    return;
  case 0x0F:
    std::snprintf(out, (size_t)cap, "lui %s, 0x%X", REGS[rt(word)],
                  imm16(word));
    return;
  case 0x10:
    if (rs(word) == 0) {
      std::snprintf(out, (size_t)cap, "mfc0 %s, $%u", REGS[rt(word)], rd(word));
    } else if (rs(word) == 4) {
      std::snprintf(out, (size_t)cap, "mtc0 %s, $%u", REGS[rt(word)], rd(word));
    } else if (rs(word) == 16) {
      fmt(out, cap, "rfe");
    } else {
      break;
    }
    return;
  case 0x12:
    if (rs(word) == 0) {
      std::snprintf(out, (size_t)cap, "mfc2 %s, $%u", REGS[rt(word)], rd(word));
    } else if (rs(word) == 2) {
      std::snprintf(out, (size_t)cap, "cfc2 %s, $%u", REGS[rt(word)], rd(word));
    } else if (rs(word) == 4) {
      std::snprintf(out, (size_t)cap, "mtc2 %s, $%u", REGS[rt(word)], rd(word));
    } else if (rs(word) == 6) {
      std::snprintf(out, (size_t)cap, "ctc2 %s, $%u", REGS[rt(word)], rd(word));
    } else {
      std::snprintf(out, (size_t)cap, "gte 0x%08X", word);
    }
    return;
  case 0x20:
    fmt_offset(out, cap, "lb", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x21:
    fmt_offset(out, cap, "lh", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x22:
    fmt_offset(out, cap, "lwl", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x23:
    fmt_offset(out, cap, "lw", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x24:
    fmt_offset(out, cap, "lbu", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x25:
    fmt_offset(out, cap, "lhu", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x26:
    fmt_offset(out, cap, "lwr", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x28:
    fmt_offset(out, cap, "sb", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x29:
    fmt_offset(out, cap, "sh", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x2A:
    fmt_offset(out, cap, "swl", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x2B:
    fmt_offset(out, cap, "sw", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x2E:
    fmt_offset(out, cap, "swr", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x32:
    fmt_offset(out, cap, "lwc2", rt(word), (s32)imm_se(word), rs(word));
    return;
  case 0x3A:
    fmt_offset(out, cap, "swc2", rt(word), (s32)imm_se(word), rs(word));
    return;
  default:
    break;
  }
  std::snprintf(out, (size_t)cap, ".word 0x%08X", word);
}
