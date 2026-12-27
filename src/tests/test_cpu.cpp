#include "base.h"
#include "machine.h"
#include "test_support.h"

#include <cstdlib>
#include <print>

static CachedBlock block_prefix(CachedBlock const* block, u32 max_ops) {
  CachedBlock partial = *block;
  if ((u32)partial.count > max_ops) {
    partial.count = (u8)max_ops;
  }
  return partial;
}

static u32 completed_block_steps(Cpu const* cpu, u32 pc) {
  return cpu->current_pc == pc + 4u ? 2u : 1u;
}

static void step_until_cycles(Machine* machine, u64 target_cycles) {
  while (machine->cpu.cycles_total < target_cycles) {
    cpu_step(&machine->cpu, &machine->bus);
  }
}

void test_block_build() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  u32 pc = 0x00100000;

  bus_write32(bus, pc + 0, 0x24080003); // addiu t0, zero, 3
  bus_write32(bus, pc + 4, 0x24090004); // addiu t1, zero, 4
  bus_write32(bus, pc + 8, 0x01095021); // addu t2, t0, t1
  write_jump(machine, pc + 12, pc);
  bus_write32(bus, pc + 16, 0); // nop

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr, "block built");
  check(block->pc == pc, "block tag");
  check(block->generation == bus->code_generation, "block generation");
  check(block->count == 5, "block count includes branch and delay slot");
  check(block->ops[0].id == BlockOp::Addiu, "block addiu id");
  check(block->ops[0].rt == 8 && block->ops[0].aux == 3,
        "block addiu operands");
  check(block->ops[2].id == BlockOp::Addu, "block addu id");
  check(block->ops[2].rd == 10, "block addu destination");
  check(block->ops[3].id == BlockOp::J, "block jump id");
  check(block->ops[3].aux == pc, "block jump target");
  check((block->ops[4].flags & BLOCK_OP_DELAY_SLOT) != 0,
        "block delay slot flag");

  CachedBlock* bios_block =
      code_cache_lookup(cache, bus, 0xBFC00000u, nullptr, 0);
  check(bios_block != nullptr && bios_block->pc == 0xBFC00000u,
        "bios fetch is cached");

  u32 watch_pc = 0x00100080;
  bus_write32(bus, watch_pc + 0, 0x24080003);
  bus_write32(bus, watch_pc + 4, 0x24090004);
  u32 watch = watch_pc + 4;
  block = code_cache_lookup(cache, bus, watch_pc, &watch, 1);
  check(block != nullptr && block->count == 1, "watch pc stops the block");

  u32 long_pc = 0x00100400;
  for (u32 i = 0; i + 1 < BLOCK_MAX_OPS; i++) {
    bus_write32(bus, long_pc + i * 4, 0);
  }
  u32 limit_branch = long_pc + (BLOCK_MAX_OPS - 1) * 4;
  bus_write32(bus, limit_branch,
              0x10000001); // branch with no room for its slot
  bus_write32(bus, limit_branch + 4, 0);
  block = code_cache_lookup(cache, bus, long_pc, nullptr, 0);
  check(block != nullptr && block->count == BLOCK_MAX_OPS - 1,
        "branch at the op limit is not included");

  u32 sr_pc = 0x00100480;
  bus_write32(bus, sr_pc + 0, 0x40886000); // mtc0 t0, SR
  bus_write32(bus, sr_pc + 4, 0x24080001); // addiu
  block = code_cache_lookup(cache, bus, sr_pc, nullptr, 0);
  check(block != nullptr && block->count == 1, "cop0 sr write ends the block");
  check((block->flags & BLOCK_FLAG_WRITES_SR) != 0,
        "cop0 sr write marks the block");

  u32 rfe_pc = 0x001004C0;
  bus_write32(bus, rfe_pc + 0, 0x42000010); // rfe
  bus_write32(bus, rfe_pc + 4, 0x24080001); // addiu
  block = code_cache_lookup(cache, bus, rfe_pc, nullptr, 0);
  check(block != nullptr && block->count == 1, "rfe ends the block");
  check((block->flags & BLOCK_FLAG_WRITES_SR) != 0, "rfe marks the block");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_block_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  emit_differential_fixtures(machine);

  u32 const pc = 0x00100000;
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 6, "differential block built");

  reset_cpu_for_program(machine, pc);
  u32 cycles = cpu_run_block(&machine->cpu, bus, block);
  Cpu block_cpu = machine->cpu;

  reset_cpu_for_program(machine, pc);
  step_until_cycles(machine, cycles);
  check_cpu_same(&block_cpu, &machine->cpu, "alu block matches single-step");

  u32 const load_pc = 0x00100100;
  block = code_cache_lookup(cache, bus, load_pc, nullptr, 0);
  check(block != nullptr && block->count == 5, "load-delay block built");

  reset_cpu_for_program(machine, load_pc);
  cycles = cpu_run_block(&machine->cpu, bus, block);
  Cpu load_block_cpu = machine->cpu;
  check(machine->cpu.gpr[8] == 0xDEADBEEFu, "load-delay value commits");
  check(machine->cpu.gpr[10] == 0, "load-delay successor sees the old value");

  reset_cpu_for_program(machine, load_pc);
  step_until_cycles(machine, cycles);
  check_cpu_same(&load_block_cpu, &machine->cpu,
                 "load-delay block matches single-step");

  machine_destroy(machine);
  arena_destroy(arena);
}
struct MemoryOpCase {
  char const* name;
  u32 opcode;
  u32 width;
};

struct MemorySpaceCase {
  char const* name;
  u32 addr;
};

static void check_memory_case(bool condition, MemoryOpCase const& op,
                              MemorySpaceCase const& space, bool misaligned,
                              char const* what) {
  if (!condition) {
    std::println(stderr, "FAIL: {} {} {} ({})", op.name, space.name,
                 misaligned ? "misaligned" : "aligned", what);
    std::abort();
  }
}

// Every width/sign class at aligned and misaligned addresses in RAM, BIOS,
// scratchpad, and I/O. The block runner and cpu_step execute the same two-op
// prefix and must agree on the value, fault state, and cycles.
void test_block_memory_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  MemoryOpCase ops[] = {
      {"lb", 0x20u, 1u},  {"lbu", 0x24u, 1u},
      {"lh", 0x21u, 2u},  {"lhu", 0x25u, 2u},
      {"lw", 0x23u, 4u},  {"sb", 0x28u, 1u},
      {"sh", 0x29u, 2u},  {"sw", 0x2Bu, 4u},
  };
  MemorySpaceCase spaces[] = {
      {"ram", 0x00100080u},
      {"bios", 0xBFC00000u},
      {"scratch", 0x1F800100u},
      {"device", DMA_BASE + DMA_DPCR_OFFSET},
  };
  u32 const data = 0x5AA5C33Cu;
  u32 case_index = 0;

  for (MemoryOpCase const& op : ops) {
    for (MemorySpaceCase const& space : spaces) {
      for (bool misaligned : {false, true}) {
        u32 pad = misaligned ? (op.width == 4u ? 2u : 1u) : 0u;
        u32 addr = space.addr + pad;
        u32 aligned = addr & ~3u;
        u32 pc = 0x00110000u + case_index * 0x20u;
        case_index++;

        u32 original = bus_read32(bus, aligned);
        bus_write32(bus, aligned, 0xA1B2C3D4u);

        bus_write32(bus, pc + 0, encode_i(op.opcode, 9, 8, addr & 0xFFFFu));
        bus_write32(bus, pc + 4, 0); // nop
        bus_write32(bus, pc + 8, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
        bus_write32(bus, pc + 12, 0); // delay slot

        CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
        check(block != nullptr && block->count >= 2,
              "memory differential block built");
        CachedBlock partial = block_prefix(block, 2);

        reset_cpu_for_program(machine, pc);
        machine->cpu.gpr[9] = addr & 0xFFFF0000u;
        machine->cpu.gpr[8] = data;
        bus->fault = false;
        u32 block_cycles = cpu_run_block(&machine->cpu, bus, &partial);
        Cpu block_cpu = machine->cpu;
        bool block_fault = bus->fault;
        bool block_immediate = bus->immediate;
        u32 block_value = bus_read32(bus, aligned);

        bus_write32(bus, aligned, 0xA1B2C3D4u);
        reset_cpu_for_program(machine, pc);
        machine->cpu.gpr[9] = addr & 0xFFFF0000u;
        machine->cpu.gpr[8] = data;
        bus->fault = false;
        u32 steps = completed_block_steps(&block_cpu, pc);
        for (u32 i = 0; i < steps; i++) {
          cpu_step(&machine->cpu, bus);
        }

        check_memory_case(cpu_state_same(&block_cpu, &machine->cpu), op, space,
                          misaligned, "state");
        check_memory_case(block_cycles == machine->cpu.cycles_total, op, space,
                          misaligned, "cycles");
        check_memory_case(block_cpu.cycles == machine->cpu.cycles, op, space,
                          misaligned, "step cycles");
        check_memory_case(block_fault == bus->fault, op, space, misaligned,
                          "fault");
        check_memory_case(block_immediate == bus->immediate, op, space,
                          misaligned, "immediate");
        check_memory_case(block_value == bus_read32(bus, aligned), op, space,
                          misaligned, "memory value");

        bus_write32(bus, aligned, original);
      }
    }
  }

  machine_destroy(machine);
  arena_destroy(arena);
}

enum OpcodeKind : u8 {
  OpcodeNormal,
  OpcodeJump,
  OpcodeJal,
};

enum OpcodeSetup : u8 {
  SetupNone,
  SetupAddOverflow,
  SetupSubOverflow,
  SetupDeviceBase,
};

struct OpcodeCase {
  char const* name;
  u32 inst;
  OpcodeKind kind;
  OpcodeSetup setup;
};

static void setup_opcode_cpu(Machine* machine, u32 pc, OpcodeSetup setup) {
  reset_cpu_for_program(machine, pc);
  for (u32 i = 1; i < 32; i++) {
    machine->cpu.gpr[i] = 0x00000100u + i * 0x10u;
  }
  machine->cpu.gpr[8] = 7;
  machine->cpu.gpr[9] = 0x00100000u;
  machine->cpu.cop0[COP0_SR] = SR_CU0 | SR_CU1 | SR_CU2 | SR_CU3;
  if (setup == SetupAddOverflow) {
    machine->cpu.gpr[8] = 0x7FFFFFFFu;
    machine->cpu.gpr[9] = 1;
  } else if (setup == SetupSubOverflow) {
    machine->cpu.gpr[8] = 0x80000000u;
    machine->cpu.gpr[9] = 1;
  } else if (setup == SetupDeviceBase) {
    machine->cpu.gpr[9] = 0x1F801000u;
  }
  machine->bus.fault = false;
}

static void check_opcode_case(bool condition, char const* name,
                              char const* what) {
  if (!condition) {
    std::println(stderr, "FAIL: {} ({})", name, what);
    std::abort();
  }
}

// Every cached BlockOp gets the same two-op prefix: the op under test and a
// nop. Branches and jumps exercise their delay slot; faults stop the block
// after one op. The full architectural snapshot, cycle count, and store value
// must match single-step execution.
void test_block_opcode_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  OpcodeCase const cases[] = {
      {"illegal", 0xFFFFFFFFu, OpcodeNormal, SetupNone},
      {"nop", 0x00000000u, OpcodeNormal, SetupNone},
      {"sll", encode_r(0, 9, 8, 2, 0x00), OpcodeNormal, SetupNone},
      {"srl", encode_r(0, 9, 8, 2, 0x02), OpcodeNormal, SetupNone},
      {"sra", encode_r(0, 9, 8, 2, 0x03), OpcodeNormal, SetupNone},
      {"sllv", encode_r(9, 8, 10, 0, 0x04), OpcodeNormal, SetupNone},
      {"srlv", encode_r(9, 8, 10, 0, 0x06), OpcodeNormal, SetupNone},
      {"srav", encode_r(9, 8, 10, 0, 0x07), OpcodeNormal, SetupNone},
      {"jr", encode_r(9, 0, 0, 0, 0x08), OpcodeNormal, SetupNone},
      {"jalr", encode_r(9, 0, 31, 0, 0x09), OpcodeNormal, SetupNone},
      {"syscall", encode_r(0, 0, 0, 0, 0x0C), OpcodeNormal, SetupNone},
      {"break", encode_r(0, 0, 0, 0, 0x0D), OpcodeNormal, SetupNone},
      {"mfhi", encode_r(0, 0, 8, 0, 0x10), OpcodeNormal, SetupNone},
      {"mthi", encode_r(8, 0, 0, 0, 0x11), OpcodeNormal, SetupNone},
      {"mflo", encode_r(0, 0, 8, 0, 0x12), OpcodeNormal, SetupNone},
      {"mtlo", encode_r(8, 0, 0, 0, 0x13), OpcodeNormal, SetupNone},
      {"mult", encode_r(8, 9, 0, 0, 0x18), OpcodeNormal, SetupNone},
      {"multu", encode_r(8, 9, 0, 0, 0x19), OpcodeNormal, SetupNone},
      {"div", encode_r(8, 9, 0, 0, 0x1A), OpcodeNormal, SetupNone},
      {"divu", encode_r(8, 9, 0, 0, 0x1B), OpcodeNormal, SetupNone},
      {"add", encode_r(8, 9, 10, 0, 0x20), OpcodeNormal, SetupNone},
      {"addu", encode_r(8, 9, 10, 0, 0x21), OpcodeNormal, SetupNone},
      {"addu-r0", encode_r(8, 9, 0, 0, 0x21), OpcodeNormal, SetupNone},
      {"sub", encode_r(8, 9, 10, 0, 0x22), OpcodeNormal, SetupNone},
      {"subu", encode_r(8, 9, 10, 0, 0x23), OpcodeNormal, SetupNone},
      {"and", encode_r(8, 9, 10, 0, 0x24), OpcodeNormal, SetupNone},
      {"or", encode_r(8, 9, 10, 0, 0x25), OpcodeNormal, SetupNone},
      {"xor", encode_r(8, 9, 10, 0, 0x26), OpcodeNormal, SetupNone},
      {"nor", encode_r(8, 9, 10, 0, 0x27), OpcodeNormal, SetupNone},
      {"slt", encode_r(8, 9, 10, 0, 0x2A), OpcodeNormal, SetupNone},
      {"sltu", encode_r(8, 9, 10, 0, 0x2B), OpcodeNormal, SetupNone},
      {"regimm", encode_i(0x01, 8, 0x10, 1), OpcodeNormal, SetupNone},
      {"j", 0, OpcodeJump, SetupNone},
      {"jal", 0, OpcodeJal, SetupNone},
      {"beq", encode_i(0x04, 8, 9, 1), OpcodeNormal, SetupNone},
      {"bne", encode_i(0x05, 8, 9, 1), OpcodeNormal, SetupNone},
      {"blez", encode_i(0x06, 8, 0, 1), OpcodeNormal, SetupNone},
      {"bgtz", encode_i(0x07, 8, 0, 1), OpcodeNormal, SetupNone},
      {"addi-overflow", encode_i(0x08, 8, 10, 1), OpcodeNormal,
       SetupAddOverflow},
      {"addiu", encode_i(0x09, 8, 10, 1), OpcodeNormal, SetupNone},
      {"slti", encode_i(0x0A, 8, 10, 1), OpcodeNormal, SetupNone},
      {"sltiu", encode_i(0x0B, 8, 10, 1), OpcodeNormal, SetupNone},
      {"andi", encode_i(0x0C, 8, 10, 0x0F), OpcodeNormal, SetupNone},
      {"ori", encode_i(0x0D, 8, 10, 0x0F), OpcodeNormal, SetupNone},
      {"xori", encode_i(0x0E, 8, 10, 0x0F), OpcodeNormal, SetupNone},
      {"lui", encode_i(0x0F, 0, 8, 0x1234), OpcodeNormal, SetupNone},
      {"cop0", 0x40086000u, OpcodeNormal, SetupNone},
      {"cop1", 0x44080000u, OpcodeNormal, SetupNone},
      {"cop2", 0x48080000u, OpcodeNormal, SetupNone},
      {"cop3", 0x4C080000u, OpcodeNormal, SetupNone},
      {"bc2", encode_i(0x12, 8, 0, 1), OpcodeNormal, SetupNone},
      {"lb", encode_i(0x20, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lh", encode_i(0x21, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwl", encode_i(0x22, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lw", encode_i(0x23, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lbu", encode_i(0x24, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lhu", encode_i(0x25, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwr", encode_i(0x26, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"sb", encode_i(0x28, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"sh", encode_i(0x29, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swl", encode_i(0x2A, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"sw", encode_i(0x2B, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"sw-device", encode_i(0x2B, 9, 8, 0xF0), OpcodeNormal, SetupDeviceBase},
      {"swr", encode_i(0x2E, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwc0", encode_i(0x30, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwc1", encode_i(0x31, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwc2", encode_i(0x32, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"lwc3", encode_i(0x33, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swc0", encode_i(0x38, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swc1", encode_i(0x39, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swc2", encode_i(0x3A, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"swc3", encode_i(0x3B, 9, 8, 0x80), OpcodeNormal, SetupNone},
      {"add-overflow", encode_r(8, 9, 10, 0, 0x20), OpcodeNormal,
       SetupAddOverflow},
      {"sub-overflow", encode_r(8, 9, 10, 0, 0x22), OpcodeNormal,
       SetupSubOverflow},
  };

  u32 case_index = 0;
  for (OpcodeCase const& op : cases) {
    u32 pc = 0x00120000u + case_index * 0x40u;
    u32 target = pc + 0x200u;
    case_index++;

    u32 inst = op.inst;
    if (op.kind == OpcodeJump) {
      inst = encode_j(0x02, target);
    } else if (op.kind == OpcodeJal) {
      inst = encode_j(0x03, target);
    }

    for (u32 word = 0; word < 8; word++) {
      bus_write32(bus, pc + word * 4, 0);
    }
    bus_write32(bus, pc, inst);

    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "opcode differential block built");
    CachedBlock partial = block_prefix(block, 2);

    bus_write32(bus, 0x00100080, 0xA1B2C3D4u);
    setup_opcode_cpu(machine, pc, op.setup);
    u32 block_cycles = cpu_run_block(&machine->cpu, bus, &partial);
    Cpu block_cpu = machine->cpu;
    bool block_fault = bus->fault;
    bool block_immediate = bus->immediate;
    u32 block_memory = bus_read32(bus, 0x00100080);

    bus_write32(bus, 0x00100080, 0xA1B2C3D4u);
    setup_opcode_cpu(machine, pc, op.setup);
    u32 steps = completed_block_steps(&block_cpu, pc);
    for (u32 step = 0; step < steps; step++) {
      cpu_step(&machine->cpu, bus);
    }

    check_opcode_case(cpu_state_same(&block_cpu, &machine->cpu), op.name,
                      "state");
    check_opcode_case(block_cycles == machine->cpu.cycles_total, op.name,
                      "cycles");
    check_opcode_case(block_cpu.cycles == machine->cpu.cycles, op.name,
                      "step cycles");
    // `written_mask` is per-instruction bookkeeping, not architectural
    // state: the block path commits a load at the end of its immediate
    // delay slot, while single-step commits it at the start of the next
    // step, so the transient mask legitimately differs.
    check_opcode_case(block_fault == bus->fault, op.name, "fault");
    check_opcode_case(block_immediate == bus->immediate, op.name, "immediate");
    check_opcode_case(block_memory == bus_read32(bus, 0x00100080), op.name,
                      "memory value");
  }

  machine_destroy(machine);
  arena_destroy(arena);
}
void test_cpu_state_differential() {
  Cpu expected{};
  Cpu actual{};
  check(cpu_state_same(&expected, &actual),
        "identical CPU snapshots compare equal");

  actual.gpr[8] ^= 1;
  check(!cpu_state_same(&expected, &actual),
        "differential detects a register divergence");

  mem_copy(&actual, &expected, (iz)sizeof(Cpu));
  actual.cycles_total++;
  check(!cpu_state_same(&expected, &actual),
        "differential detects a cycle divergence");

  mem_copy(&actual, &expected, (iz)sizeof(Cpu));
  actual.cop0[COP0_CAUSE] ^= 1;
  check(!cpu_state_same(&expected, &actual),
        "differential detects a COP0 divergence");
}

void test_load_delay_modes() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 base = 0x00100200;
  bus_write32(bus, 0x00100080, 0x12345678);
  bus_write32(bus, base + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, base + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, base + 8, 0x240A0001); // addiu t2, zero, 1
  write_jump(machine, base + 12, base);
  bus_write32(bus, base + 16, 0); // nop

  CachedBlock* block = code_cache_lookup(cache, bus, base, nullptr, 0);
  check(block != nullptr && block->ops[1].load_mode == BLOCK_LOAD_IMMEDIATE,
        "load commits immediately when the successor ignores it");

  reset_cpu_for_program(machine, base);
  u32 cycles = cpu_run_block(&machine->cpu, bus, block);
  Cpu block_cpu = machine->cpu;
  reset_cpu_for_program(machine, base);
  step_until_cycles(machine, cycles);
  check_cpu_same(&block_cpu, &machine->cpu,
                 "immediate load matches single-step");

  base += 0x40;
  bus_write32(bus, base + 0, 0x3C090010); // lui t1
  bus_write32(bus, base + 4, 0x8D280080); // lw t0
  bus_write32(bus, base + 8, 0x24080007); // addiu t0, zero, 7
  write_jump(machine, base + 12, base);
  bus_write32(bus, base + 16, 0);

  block = code_cache_lookup(cache, bus, base, nullptr, 0);
  check(block != nullptr && block->ops[1].load_mode == BLOCK_LOAD_CANCEL,
        "load is cancelled by a write to its destination");
  reset_cpu_for_program(machine, base);
  cycles = cpu_run_block(&machine->cpu, bus, block);
  mem_copy(&block_cpu, &machine->cpu, (iz)sizeof(Cpu));
  check(machine->cpu.gpr[8] == 7, "cancelled load leaves the later write");
  reset_cpu_for_program(machine, base);
  step_until_cycles(machine, cycles);
  check_cpu_same(&block_cpu, &machine->cpu,
                 "cancelled load matches single-step");

  base += 0x40;
  bus_write32(bus, base + 0, 0x3C090010); // lui t1
  bus_write32(bus, base + 4, 0x8D280080); // lw t0
  bus_write32(bus, base + 8, 0x01085021); // addu t2, t0, t0
  write_jump(machine, base + 12, base);
  bus_write32(bus, base + 16, 0);

  block = code_cache_lookup(cache, bus, base, nullptr, 0);
  check(block != nullptr && block->ops[1].load_mode == BLOCK_LOAD_DELAYED,
        "load stays delayed when the successor reads it");

  base += 0x40;
  bus_write32(bus, base + 0, 0x3C090010); // lui t1
  bus_write32(bus, base + 4, 0x8D280080); // lw t0
  bus_write32(bus, base + 8, 0x89280003); // lwl t0, 3(t1)
  write_jump(machine, base + 12, base);
  bus_write32(bus, base + 16, 0);

  block = code_cache_lookup(cache, bus, base, nullptr, 0);
  check(block != nullptr && block->ops[1].load_mode == BLOCK_LOAD_DELAYED,
        "load stays delayed before an lwl merge base");
  check(block->ops[2].load_mode == BLOCK_LOAD_IMMEDIATE,
        "lwl commits immediately when the jump ignores it");

  reset_cpu_for_program(machine, base);
  cycles = cpu_run_block(&machine->cpu, bus, block);
  mem_copy(&block_cpu, &machine->cpu, (iz)sizeof(Cpu));
  reset_cpu_for_program(machine, base);
  step_until_cycles(machine, cycles);
  check_cpu_same(&block_cpu, &machine->cpu,
                 "lwl merge-base block matches single-step");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_block_entry_interrupt_epc() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  u32 pc = 0x00100300;

  bus_write32(bus, pc + 0, 0x24080001);  // addiu t0, zero, 1
  bus_write32(bus, pc + 4, 0x24090002);  // addiu t1, zero, 2
  bus_write32(bus, pc + 8, 0x10000001);  // beq zero, zero, +1
  bus_write32(bus, pc + 12, 0);          // delay slot
  bus_write32(bus, pc + 16, 0x240A0003); // addiu t2, zero, 3
  write_jump(machine, pc + 20, pc);
  bus_write32(bus, pc + 24, 0);

  reset_cpu_for_program(machine, pc);
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 4, "interrupt epc first block");
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.pc == pc + 16, "interrupt epc reached the second block");

  // The block-entry interrupt must report the *next* instruction as EPC,
  // not the last instruction of the previous block.
  machine->cpu.current_pc = pc + 12;
  machine->cpu.cop0[COP0_SR] = SR_IEC | CAUSE_IP2;
  machine->cpu.cop0[COP0_CAUSE] = CAUSE_IP2;
  CpuWatch watch{nullptr, 0, nullptr};
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total + 10,
                watch);

  check(machine->cpu.cop0[COP0_EPC] == pc + 16, "block-entry interrupt EPC");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_block_flush() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  u32 pc = 0x00100000;

  bus_write32(bus, pc + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc + 4, pc);
  bus_write32(bus, pc + 8, 0); // nop

  CachedBlock* block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 3, "flush test block built");

  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 1, "flush test initial value");

  bus_write32(bus, pc + 0, 0x24080002); // new instruction, no flush
  bus->immediate = false;
  block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 1, "cached block runs without a flush");

  bus_write32(bus, 0xFFFE0130u, 0); // FlushCache
  bus->immediate = false;
  block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 2, "flush rebuilds the block");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_block_icache_line_eviction() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  // Two addresses in different 4 KiB pages but the same i-cache line index.
  u32 const pc_a = 0x00100400;
  u32 const pc_b = 0x00101400;

  bus_write32(bus, pc_a + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc_a + 4, pc_a);
  bus_write32(bus, pc_a + 8, 0); // nop

  CachedBlock* block = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  check(block != nullptr && block->count == 3,
        "icache test block built");
  reset_cpu_for_program(machine, pc_a);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 1, "icache test initial value");

  // A store does not invalidate a resident line; the cached block stays stale.
  bus_write32(bus, pc_a + 0, 0x24080002);
  bus->immediate = false;
  block = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  reset_cpu_for_program(machine, pc_a);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 1,
        "resident icache line serves stale code without flush");

  // Entering a different tag at the same line index evicts pc_a's line, so
  // its next lookup refetches the changed RAM word.
  bus_write32(bus, pc_b + 0, 0x24090007); // addiu t1, zero, 7
  write_jump(machine, pc_b + 4, pc_b);
  bus_write32(bus, pc_b + 8, 0);
  CachedBlock* evict = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(evict != nullptr && evict->count == 3, "evicting block built");
  block = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  reset_cpu_for_program(machine, pc_a);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 2, "evicted icache line refetches RAM code");

  // Single-step fetches occupy lines too: a fetch at pc_b evicts pc_a's line.
  bus_write32(bus, pc_a + 0, 0x24080003);
  bus->immediate = false;
  reset_cpu_for_program(machine, pc_b);
  cpu_step(&machine->cpu, bus);
  block = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  reset_cpu_for_program(machine, pc_a);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 3,
        "single-step fetch evicts a conflicting icache line");

  machine_destroy(machine);
  arena_destroy(arena);
}

static u32 mult_then_read(Machine* machine, u32 rs, u32 mult_instruction,
                          u32 read_instruction) {
  Cpu* cpu = &machine->cpu;
  cpu->cycles_total = 0;
  cpu->muldiv_ready = 0;
  cpu->gpr[4] = rs;
  cpu->gpr[5] = 3;
  run_one_instruction(machine, 0x00100200, mult_instruction);
  return run_one_instruction(machine, 0x00100204, read_instruction);
}

void test_dma_write_invalidates_code_cache() {
  Arena* arena = arena_create(64 << 20);
  Disc disc{};
  disc.present = true;
  Machine* machine = machine_create(arena, MachineConfig{.disc = &disc});
  Bus* bus = &machine->bus;
  u32 const pc = 0x00100000;

  bus_write32(bus, pc + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc + 4, pc);
  bus_write32(bus, pc + 8, 0); // delay-slot nop
  CachedBlock* block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 3, "dma invalidation block built");

  // Prepare a four-byte CD-ROM DMA source containing addiu t0, zero, 2.
  u8 const replacement[4] = {0x02, 0x00, 0x08, 0x24};
  mem_copy(machine->cdrom.data, replacement, (iz)sizeof(replacement));
  machine->cdrom.data_len = (u16)sizeof(replacement);
  machine->cdrom.data_pending = true;
  machine->cdrom.data_pos = 0;
  machine->cdrom.data_request = false;

  bus_write8(bus, CDROM_REG_INDEX, 0);
  bus_write8(bus, CDROM_REG_REQUEST, 0x80); // BFRD
  bus_write32(bus, DMA_BASE + DMA_DPCR_OFFSET, DMA_DPCR_RESET | 0x00008000u);
  bus_write32(bus, DMA_BASE + DMA_DICR_OFFSET, 0x00880000u);
  bus_write32(bus, dma_channel_addr(DMA_CHANNEL_CDROM, 0), pc); // D3_MADR
  bus_write32(bus, dma_channel_addr(DMA_CHANNEL_CDROM, 4),
              1u); // D3_BCR, one manual word
  bus_write32(bus, dma_channel_addr(DMA_CHANNEL_CDROM, 8),
              0x11000000u); // start, device to RAM
  dma_run_pending(machine);
  check(bus_read32(bus, pc) == 0x24080002u,
        "dma invalidation replacement reached RAM");

  u32 const generation = bus->code_generation;
  bus_write32(bus, dma_channel_addr(DMA_CHANNEL_CDROM, 0), pc + 0x1000u);
  bus_write32(bus, dma_channel_addr(DMA_CHANNEL_CDROM, 4), 1u);
  bus_write32(bus, dma_channel_addr(DMA_CHANNEL_CDROM, 8), 0x11000000u);
  dma_run_pending(machine);
  check(bus->code_generation == generation,
        "unrelated dma keeps cached code generation");

  block = code_cache_lookup(&machine->cache, bus, pc, nullptr, 0);
  check(block != nullptr, "dma invalidation block rebuilt");
  reset_cpu_for_program(machine, pc);
  bus->immediate = false;
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 2u,
        "dma-written instruction replaces stale cached code");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_muldiv_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Cpu* cpu = &machine->cpu;

  u32 const mult = encode_r(4, 5, 0, 0, 0x18);
  u32 const multu = encode_r(4, 5, 0, 0, 0x19);
  u32 const div = encode_r(4, 5, 0, 0, 0x1A);
  u32 const divu = encode_r(4, 5, 0, 0, 0x1B);
  u32 const mflo_v0 = encode_r(0, 0, 2, 0, 0x12);
  u32 const mfhi_v0 = encode_r(0, 0, 2, 0, 0x10);
  u32 const mthi_a0 = encode_r(4, 0, 0, 0, 0x11);

  check(mult_then_read(machine, 1, mult, mflo_v0) == 7, "fast mult stall");
  check(mult_then_read(machine, 0x1000, mult, mflo_v0) == 10,
        "medium mult stall");
  check(mult_then_read(machine, 0x100000, mult, mflo_v0) == 14,
        "slow mult stall");
  check(mult_then_read(machine, 0x100000, multu, mflo_v0) == 14,
        "slow multu stall");
  check(mult_then_read(machine, 1, div, mfhi_v0) == 37, "div stall");
  check(mult_then_read(machine, 1, divu, mfhi_v0) == 37, "divu stall");

  cpu->cycles_total = 0;
  cpu->muldiv_ready = 0;
  cpu->gpr[4] = 0x100000;
  cpu->gpr[5] = 3;
  run_one_instruction(machine, 0x00100200, mult);
  cpu->gpr[4] = 1;
  run_one_instruction(machine, 0x00100200, mult);
  check(run_one_instruction(machine, 0x00100204, mflo_v0) == 7,
        "new multiply replaces the pending one");

  cpu->cycles_total = 0;
  cpu->muldiv_ready = 0;
  cpu->gpr[4] = 0x100000;
  run_one_instruction(machine, 0x00100200, mult);
  run_one_instruction(machine, 0x00100200, mthi_a0);
  check(run_one_instruction(machine, 0x00100204, mflo_v0) == 1,
        "mthi aborts the pending multiply");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_gte_cycles() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Cpu* cpu = &machine->cpu;

  cpu->cop0[COP0_SR] = SR_CU2;
  // GTE command words: RTPS (01h), NCLIP (06h), NCDT (16h).
  constexpr u32 RTPS = 0x4A000001;
  constexpr u32 NCLIP = 0x4A000006;
  constexpr u32 NCDT = 0x4A000016;
  check(run_one_instruction(machine, 0x00100300, RTPS) == 16, "rtps cycles");
  check(run_one_instruction(machine, 0x00100300, NCLIP) == 9, "nclip cycles");
  check(run_one_instruction(machine, 0x00100300, NCDT) == 45, "ncdt cycles");
  cpu->cop0[COP0_SR] = 0;

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_load_completes_on_interrupt() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Cpu* cpu = &machine->cpu;

  bus_write32(&machine->bus, 0x00100010, 0xDEADBEEFu);
  bus_write32(&machine->bus, 0x00100000, 0x8C820000u); // lw v0, 0(a0)

  cpu->gpr[2] = 0x11111111u;
  cpu->gpr[4] = 0x00100010u;
  check(run_one_instruction(machine, 0x00100000, 0x8C820000u) == 7,
        "load cycles");
  check(cpu->gpr[2] == 0x11111111u, "load waits for its delay slot");

  // A pending interrupt between the load and its delay slot completes the load
  // while the handler runs. ps1_docs/cpu/cpuspecifications.md (Load Delay)
  cpu->cop0[COP0_SR] = SR_IEC | CAUSE_IP2;
  cpu->cop0[COP0_CAUSE] = CAUSE_IP2;
  cpu->pc = 0x00100004;
  cpu->next_pc = 0x00100008;
  cpu->current_pc = 0x00100004;
  cpu->in_delay_slot = false;
  cpu->delay_next = false;
  bus_write32(&machine->bus, 0x00100004, 0);
  cpu_step(cpu, &machine->bus);

  check(cpu->exception_taken, "interrupt taken before the delay slot");
  check(cpu->gpr[2] == 0xDEADBEEFu,
        "pending load completes before the handler");

  cpu->cop0[COP0_SR] = 0;
  cpu->cop0[COP0_CAUSE] = 0;
  machine_destroy(machine);
  arena_destroy(arena);
}
