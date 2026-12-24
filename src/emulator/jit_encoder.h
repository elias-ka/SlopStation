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
    return !failed_;
  }

  void put8(u8 value) {
    if (size_ >= BUFFER_SIZE) {
      failed_ = true;
      return;
    }
    buffer[size_++] = value;
  }

  void put16(u16 value) {
    if (size_ > BUFFER_SIZE - 2u) {
      failed_ = true;
      return;
    }
    buffer[size_++] = (u8)value;
    buffer[size_++] = (u8)(value >> 8);
  }

  void put32(u32 value) {
    if (size_ > BUFFER_SIZE - 4u) {
      failed_ = true;
      return;
    }
    buffer[size_++] = (u8)value;
    buffer[size_++] = (u8)(value >> 8);
    buffer[size_++] = (u8)(value >> 16);
    buffer[size_++] = (u8)(value >> 24);
  }

  void put64(u64 value) {
    if (size_ > BUFFER_SIZE - 8u) {
      failed_ = true;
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
    u8 rex = (u8)((w ? 8u : 0u) | (reg >= 8 ? 4u : 0u) |
                  (index >= 8 ? 2u : 0u) | (rm >= 8 ? 1u : 0u));
    if (rex != 0 || force) {
      put8((u8)(0x40u | rex));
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

  void emit_mem_rm(u8 reg_field, MemEnc const& me) {
    u8 reg = reg_field & 7u;
    if (!me.has_base) {
      modrm(0, reg, 4);
      put8((u8)(((me.has_index ? (me.index & 7u) : 4u) << 3) | 5u));
      put32((u32)me.disp);
      return;
    }
    u8 base = (u8)(me.base & 7u);
    bool const needs_sib = me.has_index || base == 4;
    u32 const index = me.has_index ? (me.index & 7u) : 4u;
    if (!needs_sib) {
      if (me.disp == 0 && base != 5) {
        modrm(0, reg, base);
      } else if (me.disp >= -128 && me.disp <= 127) {
        modrm(1, reg, base);
        put8((u8)(s8)me.disp);
      } else {
        modrm(2, reg, base);
        put32((u32)me.disp);
      }
      return;
    }
    if (me.disp == 0 && base != 5) {
      modrm(0, reg, 4);
      put8((u8)((index << 3) | base));
    } else if (me.disp >= -128 && me.disp <= 127) {
      modrm(1, reg, 4);
      put8((u8)((index << 3) | base));
      put8((u8)(s8)me.disp);
    } else {
      modrm(2, reg, 4);
      put8((u8)((index << 3) | base));
      put32((u32)me.disp);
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
    } else if (size == 2) {
      put8((u8)(0xB8 + (dst.id() & 7u)));
      put16((u16)value);
    } else if (size == 4) {
      put8((u8)(0xB8 + (dst.id() & 7u)));
      put32((u32)value);
    } else {
      put8((u8)(0xB8 + (dst.id() & 7u)));
      put64((u64)value);
    }
  }

  void mov(asmjit::x86::Gp dst, asmjit::x86::Mem src) {
    u32 size = dst.size();
    MemEnc me = decode_mem(src);
    prefix_size(size);
    emit_rex(size == 8, dst.id(), me.has_index ? me.index : 0,
             me.has_base ? me.base : 0);
    put8(size == 1 ? 0x8A : 0x8B);
    emit_mem_rm((u8)dst.id(), me);
  }

  void mov(asmjit::x86::Mem dst, asmjit::x86::Gp src) {
    u32 size = src.size();
    MemEnc me = decode_mem(dst);
    prefix_size(size);
    emit_rex(size == 8, src.id(), me.has_index ? me.index : 0,
             me.has_base ? me.base : 0);
    put8(size == 1 ? 0x88 : 0x89);
    emit_mem_rm((u8)src.id(), me);
  }

  void mov(asmjit::x86::Mem dst, asmjit::Imm imm) {
    MemEnc me = decode_mem(dst);
    u32 size = dst.size();
    s64 value = imm_value(imm);
    prefix_size(size);
    emit_rex(size == 8, 0, me.has_index ? me.index : 0,
             me.has_base ? me.base : 0);
    if (size == 1) {
      put8(0xC6);
      emit_mem_rm(0, me);
      put8((u8)value);
    } else if (size == 2) {
      put8(0xC7);
      emit_mem_rm(0, me);
      put16((u16)value);
    } else if (size == 4) {
      put8(0xC7);
      emit_mem_rm(0, me);
      put32((u32)value);
    } else {
      if (!fits_s32(value)) {
        failed_ = true;
        return;
      }
      put8(0xC7);
      emit_mem_rm(0, me);
      put32((u32)value);
    }
  }

  // --- movsx / movzx / movsxd / lea ---
  void shift_ext(Gp dst, Gp src, bool sign) {
    u32 src_size = src.size();
    if (src_size != 1 && src_size != 2) {
      failed_ = true;
      return;
    }
    u32 dst_size = dst.size();
    prefix_size(dst_size);
    emit_rex(dst_size == 8, dst.id(), 0, src.id());
    put8(0x0F);
    put8((u8)((sign ? 0xBE : 0xB6) + (src_size == 2 ? 1 : 0)));
    modrm(3, (u8)dst.id(), (u8)src.id());
  }

  void shift_ext(Gp dst, asmjit::x86::Mem src, bool sign) {
    MemEnc me = decode_mem(src);
    u32 src_size = src.size();
    if (src_size != 1 && src_size != 2) {
      failed_ = true;
      return;
    }
    u32 dst_size = dst.size();
    prefix_size(dst_size);
    emit_rex(dst_size == 8, dst.id(), me.has_index ? me.index : 0,
             me.has_base ? me.base : 0);
    put8(0x0F);
    put8((u8)((sign ? 0xBE : 0xB6) + (src_size == 2 ? 1 : 0)));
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
    emit_rex(dst.size() == 8, dst.id(), me.has_index ? me.index : 0,
             me.has_base ? me.base : 0);
    put8(0x8D);
    emit_mem_rm((u8)dst.id(), me);
  }

  // --- ALU register/register and register/immediate ---
  void alu_rr(u8 opcode, Gp dst, Gp src) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, src.id(), 0, dst.id());
    if (size == 1) {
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
    emit_rex(size == 8, 0, me.has_index ? me.index : 0,
             me.has_base ? me.base : 0);
    if (size == 1) {
      put8(0x80);
      emit_mem_rm(group, me);
      put8((u8)imm);
    } else {
      put8(0x81);
      emit_mem_rm(group, me);
      put32((u32)imm);
    }
  }

  void add(Gp dst, Gp src) { alu_rr(0x01, dst, src); }
  void add(Gp dst, Imm imm) { alu_ri(0, dst, imm_value(imm)); }
  void add(Gp dst, s64 imm) { alu_ri(0, dst, imm); }
  void sub(Gp dst, Gp src) { alu_rr(0x29, dst, src); }
  void sub(Gp dst, Imm imm) { alu_ri(5, dst, imm_value(imm)); }
  void sub(Gp dst, s64 imm) { alu_ri(5, dst, imm); }
  void and_(Gp dst, Gp src) { alu_rr(0x21, dst, src); }
  void and_(Gp dst, Imm imm) { alu_ri(4, dst, imm_value(imm)); }
  void or_(Gp dst, Gp src) { alu_rr(0x09, dst, src); }
  void or_(Gp dst, Imm imm) { alu_ri(1, dst, imm_value(imm)); }
  void xor_(Gp dst, Gp src) { alu_rr(0x31, dst, src); }
  void xor_(Gp dst, Imm imm) { alu_ri(6, dst, imm_value(imm)); }
  void cmp(Gp dst, Gp src) { alu_rr(0x39, dst, src); }
  void cmp(Gp dst, Imm imm) { alu_ri(7, dst, imm_value(imm)); }
  void cmp(Mem dst, Imm imm) { alu_ri_mem(7, dst, imm_value(imm)); }
  void cmp(Mem dst, Gp src) {
    u32 size = src.size();
    MemEnc me = decode_mem(dst);
    prefix_size(size);
    emit_rex(size == 8, src.id(), me.has_index ? me.index : 0,
             me.has_base ? me.base : 4);
    put8(size == 1 ? 0x38 : 0x39);
    emit_mem_rm((u8)src.id(), me);
  }
  void test(Gp dst, Gp src) { alu_rr(0x85, dst, src); }
  void sub(Gp dst, Mem src) {
    u32 size = dst.size();
    MemEnc me = decode_mem(src);
    prefix_size(size);
    emit_rex(size == 8, dst.id(), me.has_index ? me.index : 0,
             me.has_base ? me.base : 0);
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
  void shift(Gp dst, u8 group, Gp count) {
    u32 size = dst.size();
    (void)count;
    prefix_size(size);
    emit_rex(size == 8, 0, 0, dst.id());
    put8(0xD3);
    modrm(3, group, (u8)dst.id());
  }
  void shift_imm(Gp dst, u8 group, u32 amount) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, 0, 0, dst.id());
    put8(0xC1);
    modrm(3, group, (u8)dst.id());
    put8((u8)amount);
  }
  void shl(Gp dst, Gp count) { shift(dst, 4, count); }
  void shl(Gp dst, Imm amount) { shift_imm(dst, 4, (u32)imm_value(amount)); }
  void shr(Gp dst, Gp count) { shift(dst, 5, count); }
  void shr(Gp dst, Imm amount) { shift_imm(dst, 5, (u32)imm_value(amount)); }
  void sar(Gp dst, Gp count) { shift(dst, 7, count); }
  void sar(Gp dst, Imm amount) { shift_imm(dst, 7, (u32)imm_value(amount)); }
  void bsr(Gp dst, Gp src) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, dst.id(), 0, src.id());
    put8(0x0F);
    put8(0xBD);
    modrm(3, (u8)dst.id(), (u8)src.id());
  }
  void dec(Gp dst) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, 0, 0, dst.id());
    put8(0xFF);
    modrm(3, 1, (u8)dst.id());
  }
  void not_(Gp dst) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, 0, 0, dst.id());
    put8(0xF7);
    modrm(3, 2, (u8)dst.id());
  }

  // --- multiply/divide ---
  void group3(u8 group, Gp src) {
    u32 size = src.size();
    prefix_size(size);
    emit_rex(size == 8, 0, 0, src.id());
    put8(0xF7);
    modrm(3, group, (u8)src.id());
  }
  void mul(Gp src) { group3(4, src); }
  void imul(Gp src) { group3(5, src); }
  void div(Gp src) { group3(6, src); }
  void idiv(Gp src) { group3(7, src); }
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
    emit_rex(false, 0, me.has_index ? me.index : 0, me.has_base ? me.base : 0);
    put8(0xFF);
    emit_mem_rm(4, me);
  }
  void jmp(asmjit::Label label) {
    put8(0xE9);
    u32 disp = size_;
    add_fixup(disp, label);
    put32(0);
  }
  void jcc(u8 cc, asmjit::Label label) {
    put8(0x0F);
    put8((u8)(0x80 + cc));
    u32 disp = size_;
    add_fixup(disp, label);
    put32(0);
  }
  void je(asmjit::Label l) { jcc(4, l); }
  void jne(asmjit::Label l) { jcc(5, l); }
  void jz(asmjit::Label l) { jcc(4, l); }
  void jnz(asmjit::Label l) { jcc(5, l); }
  void jb(asmjit::Label l) { jcc(2, l); }
  void jae(asmjit::Label l) { jcc(3, l); }
  void jbe(asmjit::Label l) { jcc(6, l); }
  void jo(asmjit::Label l) { jcc(0, l); }
  void jno(asmjit::Label l) { jcc(1, l); }
  void js(asmjit::Label l) { jcc(8, l); }
  void jns(asmjit::Label l) { jcc(9, l); }
  void jl(asmjit::Label l) { jcc(12, l); }
  void jge(asmjit::Label l) { jcc(13, l); }
  void jle(asmjit::Label l) { jcc(14, l); }
  void jg(asmjit::Label l) { jcc(15, l); }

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
  void sete(Gp dst) { setcc(4, dst); }
  void setne(Gp dst) { setcc(5, dst); }
  void setl(Gp dst) { setcc(12, dst); }
  void setb(Gp dst) { setcc(2, dst); }
  void setle(Gp dst) { setcc(14, dst); }
  void setg(Gp dst) { setcc(15, dst); }
  void sets(Gp dst) { setcc(8, dst); }

  void cmovcc(u8 cc, Gp dst, Gp src) {
    u32 size = dst.size();
    prefix_size(size);
    emit_rex(size == 8, dst.id(), 0, src.id());
    put8(0x0F);
    put8((u8)(0x40 + cc));
    modrm(3, (u8)dst.id(), (u8)src.id());
  }
  void cmove(Gp dst, Gp src) { cmovcc(4, dst, src); }
  void cmovne(Gp dst, Gp src) { cmovcc(5, dst, src); }
  void cmova(Gp dst, Gp src) { cmovcc(7, dst, src); }
  void cmovbe(Gp dst, Gp src) { cmovcc(6, dst, src); }
  void cmovz(Gp dst, Gp src) { cmovcc(4, dst, src); }
  void cmovl(Gp dst, Gp src) { cmovcc(12, dst, src); }
  void cmovle(Gp dst, Gp src) { cmovcc(14, dst, src); }
  void cmovg(Gp dst, Gp src) { cmovcc(15, dst, src); }
};
