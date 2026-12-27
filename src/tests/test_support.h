#pragma once

// Shared helpers for the slopstation_test translation units.

#include "base.h"
#include "machine.h"

#include <cstdlib>
#include <print>

[[noreturn]] inline void check_fail_prefix(char const* prefix,
                                           char const* message) {
  if (prefix) {
    std::println(stderr, "FAIL ({}): {}", prefix, message);
  } else {
    std::println(stderr, "FAIL: {}", message);
  }
  std::abort();
}

inline void check(bool condition, char const* message) {
  if (!condition) {
    check_fail_prefix(nullptr, message);
  }
}

inline void check_mode(bool condition, bool fastmem, char const* message) {
  if (!condition) {
    check_fail_prefix(fastmem ? "fastmem" : "checked", message);
  }
}

inline constexpr u32 CDROM_REG_INDEX = CDROM_BASE + 0;
inline constexpr u32 CDROM_REG_RESPONSE = CDROM_BASE + 1;
inline constexpr u32 CDROM_REG_PARAMETER = CDROM_BASE + 2;
inline constexpr u32 CDROM_REG_REQUEST = CDROM_BASE + 3;

inline u32 dma_channel_addr(u32 channel, u32 offset) {
  return DMA_BASE + channel * DMA_CHANNEL_STRIDE + offset;
}

inline constexpr u32 MDEC_QUANT_TABLE_COMMAND = (2u << 29) | 1u;
inline constexpr u32 MDEC_SCALE_TABLE_COMMAND = 3u << 29;

inline void cpu_set_entry_pc(Cpu* cpu, u32 pc) {
  cpu->pc = pc;
  cpu->next_pc = pc + 4;
  cpu->current_pc = pc;
  cpu->in_delay_slot = false;
  cpu->delay_next = false;
  cpu->pending_load.valid = false;
  cpu->previous_load.valid = false;
  cpu->exception_taken = false;
}

inline u32 run_one_instruction(Machine* machine, u32 pc, u32 instruction) {
  bus_write32(&machine->bus, pc, instruction);
  Cpu* cpu = &machine->cpu;
  cpu_set_entry_pc(cpu, pc);
  return cpu_step(cpu, &machine->bus);
}

// Single data track over `data` (`sector_count` sectors of `sector_size`
// bytes). Used by CD-ROM scheduling and read fixtures.
inline void setup_single_track_disc(Disc* disc, u32 sector_count,
                                    u32 sector_size, u8* data) {
  *disc = {};
  disc->present = true;
  disc->file_count = 1;
  disc->files[0].map.data = data;
  disc->files[0].map.size = (iz)sector_count * (iz)sector_size;
  disc->files[0].sector_size = sector_size;
  disc->track_count = 1;
  disc->tracks[0].number = 1;
  disc->tracks[0].mode = DiscTrackMode::Mode2;
  disc->tracks[0].end_lba = sector_count;
  disc->lead_out_lba = sector_count;
}

inline void setup_single_track_disc(Arena* arena, Disc* disc,
                                    u32 sector_count, u32 sector_size,
                                    u8* data = nullptr) {
  if (!data) {
    data = push_array(arena, u8, (iz)sector_count * (iz)sector_size);
  }
  setup_single_track_disc(disc, sector_count, sector_size, data);
}

struct TestTrackSpec {
  u32 start_lba;
  u32 end_lba;
  DiscTrackMode mode;
};

// Multi-track disc over one contiguous file, with file offsets following the
// sector spans of the track specs.
inline void setup_multi_track_disc(Disc* disc, u32 sector_count,
                                   u32 sector_size, u8* data,
                                   TestTrackSpec const* specs, u32 count) {
  setup_single_track_disc(disc, sector_count, sector_size, data);
  disc->track_count = count;
  u32 file_offset = 0;
  for (u32 i = 0; i < count; i++) {
    DiscTrack* track = &disc->tracks[i];
    *track = {};
    track->number = (u8)(i + 1);
    track->mode = specs[i].mode;
    track->index0_lba = specs[i].start_lba;
    track->start_lba = specs[i].start_lba;
    track->end_lba = specs[i].end_lba;
    track->file_offset = file_offset;
    file_offset = (specs[i].end_lba - specs[i].start_lba) * sector_size;
  }
}

inline void setup_nop_loop(Machine* machine, u32 pc) {
  for (u32 i = 0; i < 64; i++) {
    bus_write32(&machine->bus, pc + i * 4, 0);
  }
  cpu_set_entry_pc(&machine->cpu, pc);
  machine->bus.immediate = false;
}

inline u64 gpu_lines_to_cycles(u32 lines) {
  return ((u64)lines * (u64)GPU_NTSC_LINE_HALF_CYCLES + 1u) / 2u;
}

inline u32 next_random32(u32* state) {
  u32 x = *state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

inline bool write_test_file(Str path, Str text) {
  return file_write(path, (u8 const*)text.data, text.len);
}

struct AudioFrameCounter {
  u32 frames;
};

inline void count_audio_frames(void* ctx, s16 const*, u32 frame_count) {
  ((AudioFrameCounter*)ctx)->frames += frame_count;
}

inline void reset_cpu_for_program(Machine* machine, u32 pc) {
  Cpu* cpu = &machine->cpu;
  cpu_set_entry_pc(cpu, pc);
  cpu->pending_load = {};
  cpu->previous_load = {};
  cpu->cycles = 0;
  cpu->cycles_total = 0;
  cpu->muldiv_ready = 0;
  cpu->written_mask = 0;
  cpu->hi = 0;
  cpu->lo = 0;
  mem_zero(cpu->gpr, (iz)sizeof(cpu->gpr));
  mem_zero(cpu->cop0, (iz)sizeof(cpu->cop0));
  gte_reset(&cpu->gte);
  machine->bus.immediate = false;
}

inline bool cpu_state_same(Cpu const* a, Cpu const* b) {
  return memcmp(a->gpr, b->gpr, sizeof(a->gpr)) == 0 && a->hi == b->hi &&
         a->lo == b->lo && a->pc == b->pc && a->next_pc == b->next_pc &&
         a->current_pc == b->current_pc && a->cycles_total == b->cycles_total &&
         a->muldiv_ready == b->muldiv_ready &&
         a->irq_pending == b->irq_pending &&
         a->pending_load.valid == b->pending_load.valid &&
         (!a->pending_load.valid ||
          (a->pending_load.reg == b->pending_load.reg &&
           a->pending_load.value == b->pending_load.value)) &&
         a->previous_load.valid == b->previous_load.valid &&
         a->in_delay_slot == b->in_delay_slot &&
         a->delay_next == b->delay_next && a->branch_taken == b->branch_taken &&
         a->exception_taken == b->exception_taken &&
         memcmp(a->cop0, b->cop0, sizeof(a->cop0)) == 0;
}

inline void check_cpu_same(Cpu const* a, Cpu const* b, char const* message) {
  if (cpu_state_same(a, b)) {
    return;
  }
  std::println(
      stderr,
      "FAIL: {} (pc {:08x}/{:08x} next {:08x}/{:08x} cur {:08x}/{:08x} "
      "cyc {}/{} taken {}/{} delay {}/{} in {}/{} exc {}/{} "
      "r8 {:08x}/{:08x} r9 {:08x}/{:08x} r31 {:08x}/{:08x})",
      message, a->pc, b->pc, a->next_pc, b->next_pc, a->current_pc,
      b->current_pc, a->cycles_total, b->cycles_total, a->branch_taken,
      b->branch_taken, a->delay_next, b->delay_next, a->in_delay_slot,
      b->in_delay_slot, a->exception_taken, b->exception_taken, a->gpr[8],
      b->gpr[8], a->gpr[9], b->gpr[9], a->gpr[31], b->gpr[31]);
  for (u32 i = 0; i < 32; i++) {
    if (a->gpr[i] != b->gpr[i]) {
      std::println(stderr, "  gpr{} {:08x}/{:08x}", i, a->gpr[i], b->gpr[i]);
    }
  }
  if (a->hi != b->hi || a->lo != b->lo) {
    std::println(stderr, "  hi/lo {:08x}:{:08x}/{:08x}:{:08x}", a->hi, a->lo,
                 b->hi, b->lo);
  }
  if (a->pending_load.valid || b->pending_load.valid) {
    std::println(stderr, "  pending {}/{}/{} vs {}/{}/{}",
                 a->pending_load.valid, a->pending_load.reg,
                 a->pending_load.value, b->pending_load.valid,
                 b->pending_load.reg, b->pending_load.value);
  }
  std::abort();
}

inline void write_jump(Machine* machine, u32 at, u32 target) {
  bus_write32(&machine->bus, at, 0x08000000u | ((target >> 2) & 0x03FFFFFFu));
}

inline u32 encode_i(u32 opcode, u32 rs, u32 rt, u32 imm) {
  return (opcode << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFFu);
}

inline u32 encode_r(u32 rs, u32 rt, u32 rd, u32 sa, u32 funct) {
  return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | funct;
}

inline u32 encode_j(u32 opcode, u32 target) {
  return (opcode << 26) | ((target >> 2) & 0x03FFFFFFu);
}

// ALU and load-delay programs used by both the block-interpreter and JIT
// differential tests.
inline void emit_differential_fixtures(Machine* machine) {
  Bus* bus = &machine->bus;
  u32 pc = 0x00100000;
  bus_write32(bus, pc + 0, 0x24080003);  // addiu t0, zero, 3
  bus_write32(bus, pc + 4, 0x24090004);  // addiu t1, zero, 4
  bus_write32(bus, pc + 8, 0x01095021);  // addu t2, t0, t1
  bus_write32(bus, pc + 12, 0x000A5880); // sll t3, t2, 2
  write_jump(machine, pc + 16, pc);
  bus_write32(bus, pc + 20, 0); // nop

  u32 load_pc = 0x00100100;
  bus_write32(bus, 0x00100080, 0xDEADBEEFu);
  bus_write32(bus, load_pc + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, load_pc + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, load_pc + 8, 0x01085021); // addu t2, t0, t0
  write_jump(machine, load_pc + 12, load_pc);
  bus_write32(bus, load_pc + 16, 0); // nop
}

inline void emit_test_load_imm(Bus* bus, u32* pos, u32 reg, u32 value) {
  bus_write32(bus, *pos, encode_i(0x0F, 0, reg, value >> 16)); // lui reg
  *pos += 4;
  bus_write32(bus, *pos,
              encode_i(0x0D, reg, reg, value & 0xFFFFu)); // ori reg, reg
  *pos += 4;
}

// Guest poll loop waiting for the VBlank interrupt status bit in I_STAT, then
// storing a completion marker. Used by the wait-loop fast-forward tests.
inline constexpr u32 WAIT_LOOP_ENTRY_PC = 0x00100000u;
inline constexpr u32 WAIT_LOOP_POLL_PC = 0x00100008u;
inline constexpr u32 WAIT_LOOP_MARKER_ADDR = 0x00100200u;
inline constexpr u32 WAIT_LOOP_MARKER_VALUE = 0x123u;

inline void emit_wait_vblank_loop(Machine* machine) {
  Bus* bus = &machine->bus;
  u32 pos = WAIT_LOOP_ENTRY_PC;
  emit_test_load_imm(bus, &pos, 8, 0x1F801070u); // t0 = I_STAT
  check(pos == WAIT_LOOP_POLL_PC, "wait-loop poll pc");
  bus_write32(bus, pos + 0, 0x8D090000);                     // lw t1, 0(t0)
  bus_write32(bus, pos + 4, 0);                              // load-delay slot
  bus_write32(bus, pos + 8, 0x31290001);                     // andi t1, t1, 1
  bus_write32(bus, pos + 12, encode_i(0x04, 9, 0, 0xFFFCu)); // beq t1,zero,-4
  bus_write32(bus, pos + 16, 0);                             // nop
  u32 mark = pos + 20;
  emit_test_load_imm(bus, &mark, 10, WAIT_LOOP_MARKER_ADDR); // t2 = marker
  bus_write32(bus, mark, 0x240B0123); // addiu t3, zero, 0x123
  mark += 4;
  bus_write32(bus, mark, 0xAD4B0000); // sw t3, 0(t2)
  mark += 4;
  write_jump(machine, mark, mark); // spin after completion
  mark += 4;
  bus_write32(bus, mark, 0);
  cpu_set_entry_pc(&machine->cpu, WAIT_LOOP_ENTRY_PC);
  machine->bus.immediate = false;
}

inline void setup_fast_vblank(Machine* machine) {
  machine->gpu.display_v_start = 0;
  machine->gpu.display_v_end = 10;
  machine->gpu.vblank = false;
}

inline void mdec_load_tables(Machine* machine) {
  u32 quant[32];
  for (u32 i = 0; i < 32; i++) {
    quant[i] = 0x10101010u;
  }
  bus_write32(&machine->bus, MDEC_BASE, MDEC_QUANT_TABLE_COMMAND);
  for (u32 i = 0; i < 32; i++) {
    bus_write32(&machine->bus, MDEC_BASE, quant[i]);
  }

  u32 scale[32];
  for (u32 i = 0; i < 32; i++) {
    scale[i] = (u32)MDEC_STANDARD_SCALE[i * 2] |
               ((u32)MDEC_STANDARD_SCALE[i * 2 + 1] << 16);
  }
  bus_write32(&machine->bus, MDEC_BASE, MDEC_SCALE_TABLE_COMMAND);
  for (u32 i = 0; i < 32; i++) {
    bus_write32(&machine->bus, MDEC_BASE, scale[i]);
  }
}

// Colored-macroblock stream builder for MDEC output tests. A block starts with
// a DC coefficient and carries optional (zigzag index, AC value) pairs.
struct MdecTestStream {
  u16 halfwords[1024];
  u32 count;
};

inline void mdec_test_block(MdecTestStream* s, s32 dc, u32 const* indices,
                            s32 const* values, u32 count) {
  s->halfwords[s->count++] = (u16)((1u << 10) | ((u32)dc & 0x3FFu));
  u32 last = 0;
  for (u32 i = 0; i < count; i++) {
    u32 run = indices[i] - last - 1u;
    s->halfwords[s->count++] = (u16)((run << 10) | ((u32)values[i] & 0x3FFu));
    last = indices[i];
  }
  s->halfwords[s->count++] = 0xFE00u;
}

inline void mdec_test_drain(Machine* machine) {
  for (u32 i = 0; i < 4096 && machine->mdec.decoding; i++) {
    mdec_step(&machine->mdec, MDEC_MB_CYCLES);
  }
}

inline void mdec_test_run(Machine* machine, MdecTestStream const* s,
                          u32 depth) {
  u32 words = (s->count + 1u) / 2u;
  bus_write32(&machine->bus, MDEC_BASE,
              (1u << 29) | (depth << 27) | (1u << 25) | words);
  for (u32 i = 0; i < words; i++) {
    u32 lo = s->halfwords[i * 2u];
    u32 hi = (i * 2u + 1u < s->count) ? s->halfwords[i * 2u + 1u] : 0xFE00u;
    bus_write32(&machine->bus, MDEC_BASE, lo | (hi << 16));
  }
  mdec_test_drain(machine);
}

inline void mdec_test_read(Machine* machine, u32 words, u8* out) {
  for (u32 i = 0; i < words; i++) {
    u32 value = bus_read32(&machine->bus, MDEC_BASE);
    out[i * 4u + 0] = (u8)(value & 0xFFu);
    out[i * 4u + 1] = (u8)((value >> 8) & 0xFFu);
    out[i * 4u + 2] = (u8)((value >> 16) & 0xFFu);
    out[i * 4u + 3] = (u8)((value >> 24) & 0xFFu);
  }
}

inline u32 mdec_test_hash(u8 const* data, u32 bytes) {
  u32 hash = 2166136261u;
  for (u32 i = 0; i < bytes; i++) {
    hash = (hash ^ data[i]) * 16777619u;
  }
  return hash;
}

inline void cdrom_send_command(Machine* machine, u8 command) {
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  bus_write8(&machine->bus, CDROM_REG_RESPONSE, command);
  // Most tests drive one instruction at a time and are about the response
  // sequence, not the pickup delay.
  machine->cdrom.command_timer = 0;
}

inline void cdrom_send_param(Machine* machine, u8 value) {
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
  bus_write8(&machine->bus, CDROM_REG_PARAMETER, value);
}

inline void cdrom_clear_cause(Machine* machine) {
  bus_write8(&machine->bus, CDROM_REG_INDEX, 1);
  bus_write8(&machine->bus, CDROM_REG_REQUEST, 0x07);
  bus_write8(&machine->bus, CDROM_REG_INDEX, 0);
}

inline u8 cdrom_result(Machine* machine) {
  return (u8)bus_read8(&machine->bus, CDROM_REG_RESPONSE);
}

// The HC05 needs a main-loop pass before the queued response becomes visible.
inline void cdrom_promote(Machine* machine) {
  cdrom_step(&machine->cdrom, CDROM_PROMOTE_CYCLES);
}

inline void cdrom_send_setloc(Machine* machine, u8 minute, u8 second,
                              u8 frame) {
  cdrom_send_param(machine, minute);
  cdrom_send_param(machine, second);
  cdrom_send_param(machine, frame);
  cdrom_send_command(machine, CDROM_CMD_SETLOC);
}
