#pragma once

#include "base.h"

#include <asmjit/x86.h>
#include <climits>
#include <cstdint>

// Small direct x86-64 encoder for generated blocks. It intentionally supports
// only the instruction forms the JIT emits and writes bytes into a flat
// reusable buffer, avoiding a per-block CodeHolder/Assembler pipeline.
class JitEncoder {
public:
  using Gp = asmjit::x86::Gp;
  using Mem = asmjit::x86::Mem;
  using Imm = asmjit::Imm;

  enum : u32 {
    BUFFER_SIZE = 32768,
    MAX_LABELS = 256,
    MAX_FIXUPS = 1024,
  };

  // x86 condition codes used by jcc/setcc/cmovcc.
  enum : u8 {
    CC_O = 0,
    CC_NO = 1,
    CC_B = 2,
    CC_AE = 3,
    CC_E = 4,
    CC_NE = 5,
    CC_BE = 6,
    CC_A = 7,
    CC_S = 8,
    CC_NS = 9,
    CC_L = 12,
    CC_GE = 13,
    CC_LE = 14,
    CC_G = 15,
  };

  // ALU / unary / group-3 opcode extension fields in ModRM.reg.
  enum : u8 {
    ALU_ADD = 0,
    ALU_OR = 1,
    ALU_AND = 4,
    ALU_SUB = 5,
    ALU_XOR = 6,
    ALU_CMP = 7,
    SHIFT_SHL = 4,
    SHIFT_SHR = 5,
    SHIFT_SAR = 7,
    UNARY_DEC = 1,
    UNARY_NOT = 2,
    GROUP3_MUL = 4,
    GROUP3_IMUL = 5,
    GROUP3_DIV = 6,
    GROUP3_IDIV = 7,
  };

  static constexpr u8 REX_BASE = 0x40;
  static constexpr u8 REX_W = 0x08;
  static constexpr u8 REX_R = 0x04;
  static constexpr u8 REX_X = 0x02;
  static constexpr u8 REX_B = 0x01;

  u8 buffer[BUFFER_SIZE];
  u32 size_ = 0;
  bool failed_ = false;
  u32 next_label_ = 0;
  u32 label_offsets_[MAX_LABELS] = {};
  bool label_bound_[MAX_LABELS] = {};
  struct Fixup {
    u32 disp_offset;
    u32 label_id;
  };
  Fixup fixups_[MAX_FIXUPS] = {};
  u32 fixup_count_ = 0;

  void reset() {
    u32 const used = next_label_ < MAX_LABELS ? next_label_ : MAX_LABELS;
    size_ = 0;
    failed_ = false;
    next_label_ = 0;
    fixup_count_ = 0;
    for (u32 i = 0; i < used; i++) {
      label_offsets_[i] = 0;
      label_bound_[i] = false;
    }
  }

  bool failed() const { return failed_; }
  u8 const* data() const { return buffer; }
  u32 code_size() const { return size_; }
  size_t offset() const { return size_; }

  asmjit::Label new_label() {
    u32 id = next_label_++;
    if (id >= MAX_LABELS) {
      failed_ = true;
      id = MAX_LABELS - 1;
    }
    return asmjit::Label(id);
  }

  void bind(asmjit::Label label) {
    u32 id = label.id();
    if (id >= MAX_LABELS) {
      failed_ = true;
      return;
    }
    label_offsets_[id] = size_;
    label_bound_[id] = true;
  }

  bool finalize() {
    if (failed_) {
      return false;
    }
    for (u32 i = 0; i < fixup_count_; i++) {
      Fixup const& fixup = fixups_[i];
      if (fixup.label_id >= MAX_LABELS || !label_bound_[fixup.label_id]) {
        return false;
      }
      s64 delta =
          (s64)label_offsets_[fixup.label_id] - (s64)(fixup.disp_offset + 4);
      if (delta < INT32_MIN || delta > INT32_MAX) {
        return false;
      }
      u32 value = (u32)(s32)delta;
      mem_copy(&buffer[fixup.disp_offset], &value, (iz)sizeof(value));
    }
    return true;
  }

  bool ensure_space(u32 bytes) {
    if (size_ > BUFFER_SIZE - bytes) {
      failed_ = true;
      return false;
    }
    return true;
  }

  void put8(u8 value) {
    if (!ensure_space(1)) {
      return;
    }
    buffer[size_++] = value;
  }

  void put16(u16 value) {
    if (!ensure_space(2)) {
      return;
    }
    buffer[size_++] = (u8)value;
    buffer[size_++] = (u8)(value >> 8);
  }

  void put32(u32 value) {
    if (!ensure_space(4)) {
      return;
    }
    buffer[size_++] = (u8)value;
    buffer[size_++] = (u8)(value >> 8);
    buffer[size_++] = (u8)(value >> 16);
    buffer[size_++] = (u8)(value >> 24);
  }

  void put64(u64 value) {
    if (!ensure_space(8)) {
      return;
    }
    buffer[size_++] = (u8)value;
    buffer[size_++] = (u8)(value >> 8);
    buffer[size_++] = (u8)(value >> 16);
    buffer[size_++] = (u8)(value >> 24);
    buffer[size_++] = (u8)(value >> 32);
    buffer[size_++] = (u8)(value >> 40);
    buffer[size_++] = (u8)(value >> 48);
    buffer[size_++] = (u8)(value >> 56);
  }

  void modrm(u8 mod, u8 reg, u8 rm) {
    put8((u8)((mod << 6) | ((reg & 7) << 3) | (rm & 7)));
  }

  void prefix_size(u32 size) {
    if (size == 2) {
      put8(0x66);
    }
  }

  void emit_rex(bool w, u32 reg, u32 index, u32 rm, bool force = false) {
    u8 rex = (u8)((w ? REX_W : 0u) | (reg >= 8 ? REX_R : 0u) |
                  (index >= 8 ? REX_X : 0u) | (rm >= 8 ? REX_B : 0u));
    if (rex != 0 || force) {
      put8((u8)(REX_BASE | rex));
    }
  }

  struct MemEnc {
    bool has_base;
    bool has_index;
    u32 base;
    u32 index;
    s64 disp;
  };

  static MemEnc decode_mem(asmjit::x86::Mem const& mem) {
    MemEnc out{};
    out.has_base = mem.has_base();
    out.has_index = mem.has_index();
    out.base = out.has_base ? mem.base_id() : 0;
    out.index = out.has_index ? mem.index_id() : 0;
    out.disp = mem.has_offset() ? mem.offset() : 0;
    return out;
  }

  static u32 mem_base_id(MemEnc const& me) { return me.has_base ? me.base : 0; }

  static u32 mem_index_id(MemEnc const& me) {
    return me.has_index ? me.index : 0;
  }

  void emit_modrm_disp(u8 reg, u8 rm, u8 base_low, u8 index_low, bool has_sib,
                       s64 disp) {
    u8 mod;
    if (disp == 0 && base_low != 5) {
      mod = 0;
    } else if (disp >= -128 && disp <= 127) {
      mod = 1;
    } else {
      mod = 2;
    }
    modrm(mod, reg, rm);
    if (has_sib) {
      put8((u8)((index_low << 3) | base_low));
    }
    if (mod == 1) {
      put8((u8)(s8)disp);
    } else if (mod == 2) {
      put32((u32)disp);
    }
  }

  void emit_mem_rm(u8 reg_field, MemEnc const& me) {
    u8 reg = reg_field & 7u;
    if (!me.has_base) {
      modrm(0, reg, 4);
      put8((u8)(((me.has_index ? (me.index & 7u) : 4u) << 3) | 5u));
      put32((u32)me.disp);
      return;
    }
    u8 base = (u8)(me.base & 7u);
    u8 index = me.has_index ? (u8)(me.index & 7u) : 4u;
    bool const needs_sib = me.has_index || base == 4;
    if (!needs_sib) {
      emit_modrm_disp(reg, base, base, index, false, me.disp);
    } else {
      emit_modrm_disp(reg, 4, base, index, true, me.disp);
    }
  }

  static s64 imm_value(asmjit::Imm const& imm) { return imm.value(); }

  static bool fits_s32(s64 value) {
    return value >= INT32_MIN && value <= INT32_MAX;
  }

  // --- mov ---
  void mov(asmjit::x86::Gp dst, asmjit::x86::Gp src) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, src.id(), 0, dst.id());
    put8(size == 1 ? 0x88 : 0x89);
    modrm(3, (u8)src.id(), (u8)dst.id());
  }

  void mov(asmjit::x86::Gp dst, asmjit::Imm imm) {
    u32 size = dst.size();
    s64 value = imm_value(imm);
    prefix_size(size);
    emit_rex(size == 8, 0, 0, dst.id());
    if (size == 1) {
      put8((u8)(0xB0 + (dst.id() & 7u)));
      put8((u8)value);
      return;
    }
    put8((u8)(0xB8 + (dst.id() & 7u)));
    if (size == 2) {
      put16((u16)value);
    } else if (size == 4) {
      put32((u32)value);
    } else {
      put64((u64)value);
    }
  }

  void mov(asmjit::x86::Gp dst, asmjit::x86::Mem src) {
    u32 size = dst.size();
    MemEnc me = decode_mem(src);
    prefix_size(size);
    emit_rex(size == 8, dst.id(), mem_index_id(me), mem_base_id(me));
    put8(size == 1 ? 0x8A : 0x8B);
    emit_mem_rm((u8)dst.id(), me);
  }

  void mov(asmjit::x86::Mem dst, asmjit::x86::Gp src) {
    u32 size = src.size();
    MemEnc me = decode_mem(dst);
    prefix_size(size);
    emit_rex(size == 8, src.id(), mem_index_id(me), mem_base_id(me));
    put8(size == 1 ? 0x88 : 0x89);
    emit_mem_rm((u8)src.id(), me);
  }

  void mov(asmjit::x86::Mem dst, asmjit::Imm imm) {
    MemEnc me = decode_mem(dst);
    u32 size = dst.size();
    s64 value = imm_value(imm);
    bool const fits = size != 8 || fits_s32(value);
    prefix_size(size);
    emit_rex(size == 8, 0, mem_index_id(me), mem_base_id(me));
    if (!fits) {
      failed_ = true;
      return;
    }
    put8(size == 1 ? 0xC6 : 0xC7);
    emit_mem_rm(0, me);
    if (size == 1) {
      put8((u8)value);
    } else if (size == 2) {
      put16((u16)value);
    } else {
      put32((u32)value);
    }
  }

  // --- movsx / movzx / movsxd / lea ---
  static bool shift_ext_opcode(bool sign, u32 src_size, u8* opcode) {
    if (src_size != 1 && src_size != 2) {
      return false;
    }
    *opcode = (u8)((sign ? 0xBE : 0xB6) + (src_size == 2 ? 1 : 0));
    return true;
  }

  void shift_ext(Gp dst, Gp src, bool sign) {
    u8 opcode = 0;
    if (!shift_ext_opcode(sign, src.size(), &opcode)) {
      failed_ = true;
      return;
    }
    u32 dst_size = dst.size();
    prefix_size(dst_size);
    emit_rex(dst_size == 8, dst.id(), 0, src.id());
    put8(0x0F);
    put8(opcode);
    modrm(3, (u8)dst.id(), (u8)src.id());
  }

  void shift_ext(Gp dst, asmjit::x86::Mem src, bool sign) {
    MemEnc me = decode_mem(src);
    u8 opcode = 0;
    if (!shift_ext_opcode(sign, src.size(), &opcode)) {
      failed_ = true;
      return;
    }
    u32 dst_size = dst.size();
    prefix_size(dst_size);
    emit_rex(dst_size == 8, dst.id(), mem_index_id(me), mem_base_id(me));
    put8(0x0F);
    put8(opcode);
    emit_mem_rm((u8)dst.id(), me);
  }

  void movsx(Gp dst, Gp src) { shift_ext(dst, src, true); }
  void movsx(Gp dst, Mem src) { shift_ext(dst, src, true); }
  void movzx(Gp dst, Gp src) { shift_ext(dst, src, false); }
  void movzx(Gp dst, Mem src) { shift_ext(dst, src, false); }

  void movsxd(Gp dst, Gp src) {
    emit_rex(true, dst.id(), 0, src.id());
    put8(0x63);
    modrm(3, (u8)dst.id(), (u8)src.id());
  }

  void lea(Gp dst, Mem src) {
    MemEnc me = decode_mem(src);
    emit_rex(dst.size() == 8, dst.id(), mem_index_id(me), mem_base_id(me));
    put8(0x8D);
    emit_mem_rm((u8)dst.id(), me);
  }

  // --- ALU register/register and register/immediate ---
  void alu_rr(u8 opcode, Gp dst, Gp src) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, src.id(), 0, dst.id());
    if (size == 1) {
      // 8-bit ALU forms use the opcode one lower than the 32/64-bit form.
      opcode--;
    }
    put8(opcode);
    modrm(3, (u8)src.id(), (u8)dst.id());
  }

  void alu_ri(u8 group, Gp dst, s64 imm) {
    u32 size = dst.size();
    prefix_size(size);
    if (size == 1) {
      emit_rex(false, 0, 0, dst.id());
      put8(0x80);
      modrm(3, group, (u8)dst.id());
      put8((u8)imm);
      return;
    }
    emit_rex(size == 8, 0, 0, dst.id());
    if (size == 8 && !fits_s32(imm)) {
      failed_ = true;
      return;
    }
    put8(0x81);
    modrm(3, group, (u8)dst.id());
    put32((u32)imm);
  }

  void alu_ri_mem(u8 group, Mem dst, s64 imm) {
    MemEnc me = decode_mem(dst);
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, 0, mem_index_id(me), mem_base_id(me));
    put8(size == 1 ? 0x80 : 0x81);
    emit_mem_rm(group, me);
    if (size == 1) {
      put8((u8)imm);
    } else {
      put32((u32)imm);
    }
  }

  void add(Gp dst, Gp src) { alu_rr(0x01, dst, src); }
  void add(Gp dst, Imm imm) { alu_ri(ALU_ADD, dst, imm_value(imm)); }
  void add(Gp dst, s64 imm) { alu_ri(ALU_ADD, dst, imm); }
  void sub(Gp dst, Gp src) { alu_rr(0x29, dst, src); }
  void sub(Gp dst, Imm imm) { alu_ri(ALU_SUB, dst, imm_value(imm)); }
  void sub(Gp dst, s64 imm) { alu_ri(ALU_SUB, dst, imm); }
  void and_(Gp dst, Gp src) { alu_rr(0x21, dst, src); }
  void and_(Gp dst, Imm imm) { alu_ri(ALU_AND, dst, imm_value(imm)); }
  void or_(Gp dst, Gp src) { alu_rr(0x09, dst, src); }
  void or_(Gp dst, Imm imm) { alu_ri(ALU_OR, dst, imm_value(imm)); }
  void xor_(Gp dst, Gp src) { alu_rr(0x31, dst, src); }
  void xor_(Gp dst, Imm imm) { alu_ri(ALU_XOR, dst, imm_value(imm)); }
  void cmp(Gp dst, Gp src) { alu_rr(0x39, dst, src); }
  void cmp(Gp dst, Imm imm) { alu_ri(ALU_CMP, dst, imm_value(imm)); }
  void cmp(Mem dst, Imm imm) { alu_ri_mem(ALU_CMP, dst, imm_value(imm)); }
  void cmp(Mem dst, Gp src) {
    u32 size = src.size();
    MemEnc me = decode_mem(dst);
    prefix_size(size);
    emit_rex(size == 8, src.id(), mem_index_id(me), mem_base_id(me));
    put8(size == 1 ? 0x38 : 0x39);
    emit_mem_rm((u8)src.id(), me);
  }
  void test(Gp dst, Gp src) { alu_rr(0x85, dst, src); }
  void sub(Gp dst, Mem src) {
    u32 size = dst.size();
    MemEnc me = decode_mem(src);
    prefix_size(size);
    emit_rex(size == 8, dst.id(), mem_index_id(me), mem_base_id(me));
    put8(0x2B);
    emit_mem_rm((u8)dst.id(), me);
  }
  void test(Gp dst, Imm imm) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, 0, 0, dst.id());
    if (size == 1) {
      put8(0xF6);
      modrm(3, 0, (u8)dst.id());
      put8((u8)imm_value(imm));
    } else {
      put8(0xF7);
      modrm(3, 0, (u8)dst.id());
      put32((u32)imm_value(imm));
    }
  }

  // --- shifts, unary, bit scan ---
  void emit_group_op(Gp reg, u8 opcode, u8 group) {
    u32 size = reg.size();
    prefix_size(size);
    emit_rex(size == 8, 0, 0, reg.id());
    put8(opcode);
    modrm(3, group, (u8)reg.id());
  }
  void shift(Gp dst, u8 group, Gp /*count*/) {
    emit_group_op(dst, 0xD3, group);
  }
  void shift_imm(Gp dst, u8 group, u32 amount) {
    emit_group_op(dst, 0xC1, group);
    put8((u8)amount);
  }
  void shl(Gp dst, Gp count) { shift(dst, SHIFT_SHL, count); }
  void shl(Gp dst, Imm amount) {
    shift_imm(dst, SHIFT_SHL, (u32)imm_value(amount));
  }
  void shr(Gp dst, Gp count) { shift(dst, SHIFT_SHR, count); }
  void shr(Gp dst, Imm amount) {
    shift_imm(dst, SHIFT_SHR, (u32)imm_value(amount));
  }
  void sar(Gp dst, Gp count) { shift(dst, SHIFT_SAR, count); }
  void sar(Gp dst, Imm amount) {
    shift_imm(dst, SHIFT_SAR, (u32)imm_value(amount));
  }
  void bsr(Gp dst, Gp src) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, dst.id(), 0, src.id());
    put8(0x0F);
    put8(0xBD);
    modrm(3, (u8)dst.id(), (u8)src.id());
  }
  void dec(Gp dst) { emit_group_op(dst, 0xFF, UNARY_DEC); }
  void not_(Gp dst) { emit_group_op(dst, 0xF7, UNARY_NOT); }

  // --- multiply/divide ---
  void group3(u8 group, Gp src) { emit_group_op(src, 0xF7, group); }
  void mul(Gp src) { group3(GROUP3_MUL, src); }
  void imul(Gp src) { group3(GROUP3_IMUL, src); }
  void div(Gp src) { group3(GROUP3_DIV, src); }
  void idiv(Gp src) { group3(GROUP3_IDIV, src); }
  void cdq() { put8(0x99); }

  // --- stack, calls, returns, labels ---
  void push(Gp reg) {
    emit_rex(false, 0, 0, reg.id());
    put8((u8)(0x50 + (reg.id() & 7u)));
  }
  void pop(Gp reg) {
    emit_rex(false, 0, 0, reg.id());
    put8((u8)(0x58 + (reg.id() & 7u)));
  }
  void ret() { put8(0xC3); }
  void nop() { put8(0x90); }
  void call(Gp reg) {
    emit_rex(false, 0, 0, reg.id());
    put8(0xFF);
    modrm(3, 2, (u8)reg.id());
  }
  void jmp(Gp reg) {
    emit_rex(false, 0, 0, reg.id());
    put8(0xFF);
    modrm(3, 4, (u8)reg.id());
  }
  void jmp(Mem mem) {
    MemEnc me = decode_mem(mem);
    emit_rex(false, 0, mem_index_id(me), mem_base_id(me));
    put8(0xFF);
    emit_mem_rm(4, me);
  }
  void put_rel32_fixup(asmjit::Label label) {
    u32 disp = size_;
    add_fixup(disp, label);
    put32(0);
  }
  void jmp(asmjit::Label label) {
    put8(0xE9);
    put_rel32_fixup(label);
  }
  void jcc(u8 cc, asmjit::Label label) {
    put8(0x0F);
    put8((u8)(0x80 + cc));
    put_rel32_fixup(label);
  }
  void je(asmjit::Label l) { jcc(CC_E, l); }
  void jne(asmjit::Label l) { jcc(CC_NE, l); }
  void jz(asmjit::Label l) { je(l); }
  void jnz(asmjit::Label l) { jne(l); }
  void jb(asmjit::Label l) { jcc(CC_B, l); }
  void jae(asmjit::Label l) { jcc(CC_AE, l); }
  void jbe(asmjit::Label l) { jcc(CC_BE, l); }
  void jo(asmjit::Label l) { jcc(CC_O, l); }
  void jno(asmjit::Label l) { jcc(CC_NO, l); }
  void js(asmjit::Label l) { jcc(CC_S, l); }
  void jns(asmjit::Label l) { jcc(CC_NS, l); }
  void jl(asmjit::Label l) { jcc(CC_L, l); }
  void jge(asmjit::Label l) { jcc(CC_GE, l); }
  void jle(asmjit::Label l) { jcc(CC_LE, l); }
  void jg(asmjit::Label l) { jcc(CC_G, l); }

  void add_fixup(u32 disp, asmjit::Label label) {
    if (fixup_count_ >= MAX_FIXUPS) {
      failed_ = true;
      return;
    }
    fixups_[fixup_count_++] = {disp, label.id()};
  }

  // --- setcc / cmovcc ---
  void setcc(u8 cc, Gp dst) {
    emit_rex(false, 0, 0, dst.id());
    put8(0x0F);
    put8((u8)(0x90 + cc));
    modrm(3, 0, (u8)dst.id());
  }
  void sete(Gp dst) { setcc(CC_E, dst); }
  void setne(Gp dst) { setcc(CC_NE, dst); }
  void setl(Gp dst) { setcc(CC_L, dst); }
  void setb(Gp dst) { setcc(CC_B, dst); }
  void setle(Gp dst) { setcc(CC_LE, dst); }
  void setg(Gp dst) { setcc(CC_G, dst); }
  void sets(Gp dst) { setcc(CC_S, dst); }
  void setns(Gp dst) { setcc(CC_NS, dst); }

  void cmovcc(u8 cc, Gp dst, Gp src) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, dst.id(), 0, src.id());
    put8(0x0F);
    put8((u8)(0x40 + cc));
    modrm(3, (u8)dst.id(), (u8)src.id());
  }
  void cmove(Gp dst, Gp src) { cmovcc(CC_E, dst, src); }
  void cmovne(Gp dst, Gp src) { cmovcc(CC_NE, dst, src); }
  void cmova(Gp dst, Gp src) { cmovcc(CC_A, dst, src); }
  void cmovbe(Gp dst, Gp src) { cmovcc(CC_BE, dst, src); }
  void cmovz(Gp dst, Gp src) { cmove(dst, src); }
  void cmovl(Gp dst, Gp src) { cmovcc(CC_L, dst, src); }
  void cmovle(Gp dst, Gp src) { cmovcc(CC_LE, dst, src); }
  void cmovg(Gp dst, Gp src) { cmovcc(CC_G, dst, src); }
};
