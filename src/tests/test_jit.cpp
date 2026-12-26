#include "base.h"
#include "debug_server.h"
#include "machine.h"
#include "test_support.h"

#if SLOP_ENABLE_JIT
#include "jit.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>

#if SLOP_ENABLE_JIT
static u32 jit_executed_op_count(CachedBlock const* block, Cpu const* cpu) {
  if (cpu->current_pc >= block->pc &&
      cpu->current_pc < block->pc + 4u * (u32)block->count) {
    return (cpu->current_pc - block->pc) / 4u + 1u;
  }
  return block->count;
}

// Compares a compiled block's architectural result and cycles with the block
// interpreter over the op prefix the JIT actually executed (slow/faulting
// accesses end a compiled block early).
static void check_jit_matches_block_prefix(Machine* machine, CachedBlock* block,
                                           Cpu const* jit_cpu, u32 jit_cycles,
                                           u32 pc, char const* label) {
  CachedBlock partial = *block;
  partial.count = (u8)jit_executed_op_count(block, jit_cpu);
  reset_cpu_for_program(machine, pc);
  machine->bus.fault = false;
  machine->bus.immediate = false;
  u32 ref_cycles = cpu_run_block(&machine->cpu, &machine->bus, &partial);
  check_cpu_same(jit_cpu, &machine->cpu, label);
  check(jit_cycles == ref_cycles, label);
}

static void check_jit_block(Machine* machine, CachedBlock* block, u32 pc,
                            char const* label) {
  CodeCache* cache = &machine->cache;
  if (cache->jit == nullptr) {
    cache->jit = jit_create(machine->persistent);
  }
  check(cache->jit != nullptr, label);

  if (block->jit_entry == nullptr) {
    check(code_cache_compile_jit(cache, &machine->bus, block), label);
  }
  void* entry = block->jit_entry;
  check(entry != nullptr, label);

  reset_cpu_for_program(machine, pc);
  if (cache->jit->bind != nullptr) {
    cache->jit->bind(cache->jit->ctx, &machine->bus);
  }
  u32 jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
      &machine->cpu, &machine->bus, nullptr, 0);
  if (cache->jit->unbind != nullptr) {
    cache->jit->unbind(cache->jit->ctx);
  }
  Cpu jit_cpu = machine->cpu;
  check_jit_matches_block_prefix(machine, block, &jit_cpu, jit_cycles, pc,
                                 label);
}

void test_jit_branch_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  // Taken bne.
  u32 pc = 0x00100300;
  bus_write32(bus, pc + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, pc + 4, 0x15090002); // bne t0, t1, +2
  bus_write32(bus, pc + 8, 0);          // delay slot
  bus_write32(bus, pc + 12, 0);         // target
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit taken bne block built");
  check_jit_block(machine, block, pc, "jit taken bne matches");

  // Not-taken bne.
  u32 nt = 0x00100340;
  bus_write32(bus, nt + 0, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, nt + 4, 0x15090002); // bne t0, t1, +2
  bus_write32(bus, nt + 8, 0);
  bus_write32(bus, nt + 12, 0);
  block = code_cache_lookup(cache, bus, nt, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit not-taken bne block built");
  check_jit_block(machine, block, nt, "jit not-taken bne matches");

  // jal writes the link and takes the target.
  u32 jal = 0x00100380;
  u32 jal_target = 0x001003C0;
  bus_write32(bus, jal + 0, 0x0C000000u | ((jal_target >> 2) & 0x03FFFFFFu));
  bus_write32(bus, jal + 4, 0);
  block = code_cache_lookup(cache, bus, jal, nullptr, 0);
  check(block != nullptr && block->count == 2, "jit jal block built");
  check_jit_block(machine, block, jal, "jit jal matches");

  // bltzal links whether or not the branch is taken. The branch offset is
  // relative to the delay slot (branch pc + 4).
  u32 bltzal = 0x00100400;
  u32 bltzal_target = 0x00100440;
  bus_write32(bus, bltzal + 0, 0x2408FFFF); // addiu t0, zero, -1
  u32 offset = ((bltzal_target - (bltzal + 8)) >> 2) & 0xFFFFu;
  bus_write32(bus, bltzal + 4, 0x05100000u | offset); // bltzal t0, target
  bus_write32(bus, bltzal + 8, 0);
  block = code_cache_lookup(cache, bus, bltzal, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit bltzal block built");
  check_jit_block(machine, block, bltzal, "jit bltzal matches");
  check(machine->cpu.pc == bltzal_target, "jit bltzal targets the branch target");
  check(machine->cpu.gpr[31] == bltzal + 12, "jit bltzal links after delay slot");

  // beq taken and not taken.
  u32 beq = 0x00100480;
  bus_write32(bus, beq + 0, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, beq + 4, 0x11090002); // beq t0, t1, +2
  bus_write32(bus, beq + 8, 0);
  bus_write32(bus, beq + 12, 0);
  block = code_cache_lookup(cache, bus, beq, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit taken beq block built");
  check_jit_block(machine, block, beq, "jit taken beq matches");

  u32 beq_nt = 0x001004C0;
  bus_write32(bus, beq_nt + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, beq_nt + 4, 0x11090002); // beq t0, t1, +2
  bus_write32(bus, beq_nt + 8, 0);
  bus_write32(bus, beq_nt + 12, 0);
  block = code_cache_lookup(cache, bus, beq_nt, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit not-taken beq block built");
  check_jit_block(machine, block, beq_nt, "jit not-taken beq matches");

  // blez and bgtz.
  u32 blez = 0x00100500;
  bus_write32(bus, blez + 0, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, blez + 4, 0x19000002); // blez t0, +2
  bus_write32(bus, blez + 8, 0);
  bus_write32(bus, blez + 12, 0);
  block = code_cache_lookup(cache, bus, blez, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit blez block built");
  check_jit_block(machine, block, blez, "jit blez matches");

  u32 bgtz = 0x00100540;
  bus_write32(bus, bgtz + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, bgtz + 4, 0x1D000002); // bgtz t0, +2
  bus_write32(bus, bgtz + 8, 0);
  bus_write32(bus, bgtz + 12, 0);
  block = code_cache_lookup(cache, bus, bgtz, nullptr, 0);
  check(block != nullptr && block->count == 3, "jit bgtz block built");
  check_jit_block(machine, block, bgtz, "jit bgtz matches");

  // jalr must read its target before writing the link, even when rd == rs.
  u32 jalr = 0x00100580;
  bus_write32(bus, jalr + 0, 0x3C080010); // lui t0, 0x0010
  bus_write32(bus, jalr + 4, 0x350804C0); // ori t0, t0, 0x04C0
  bus_write32(bus, jalr + 8, 0x01004009); // jalr t0, t0
  bus_write32(bus, jalr + 12, 0);         // delay slot
  block = code_cache_lookup(cache, bus, jalr, nullptr, 0);
  check(block != nullptr && block->count == 4, "jit jalr block built");
  check_jit_block(machine, block, jalr, "jit jalr matches");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_r0_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100600;
  bus_write32(bus, pc + 0, 0x24080003);  // addiu t0, zero, 3
  bus_write32(bus, pc + 4, 0x01000021);  // addu zero, t0, t0
  bus_write32(bus, pc + 8, 0x3C001234);  // lui zero, 0x1234
  bus_write32(bus, pc + 12, 0x00080080); // sll zero, t0, 2
  write_jump(machine, pc + 16, pc);
  bus_write32(bus, pc + 20, 0);

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 6, "jit r0 block built");
  check_jit_block(machine, block, pc, "jit r0 block matches");
  check(machine->cpu.gpr[0] == 0, "r0 remains zero after JIT execution");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_hot_threshold() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100B00;
  write_jump(machine, pc, pc);
  bus_write32(bus, pc + 4, 0);
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 2, "hot threshold block built");
  check(block->jit_state == JitState::None, "hot threshold block starts cold");

  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "hot threshold backend created");

  reset_cpu_for_program(machine, pc);
  CpuWatch watch{};
  cpu_run_until(&machine->cpu, bus, cache, 200, watch);
  check(block->hot == 1, "hot threshold increments once on first entry");
  check(block->jit_state == JitState::Compiled,
        "hot threshold block compiles on first entry");
  check(block->jit_entry != nullptr, "hot threshold block has an entry");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_generation_flush() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100B40;
  write_jump(machine, pc, pc);
  bus_write32(bus, pc + 4, 0);
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 2, "generation flush block built");

  cache->jit = jit_create(machine->persistent);
  u64 const hot_budget = (u64)BLOCK_JIT_HOT_THRESHOLD * 4u + 20u;
  reset_cpu_for_program(machine, pc);
  cpu_run_until(&machine->cpu, bus, cache, hot_budget, {});
  check(block->jit_state == JitState::Compiled,
        "generation flush block compiled");

  // A pure guest flush with unchanged words keeps the compiled block and its
  // patched callsites.
  bus->code_generation++;
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry != nullptr, "pure flush keeps the JIT entry");
  check(block->jit_state == JitState::Compiled,
        "pure flush keeps the JIT state");

  // Changed instruction words force a rebuild and discard the compiled code.
  bus_write32(bus, pc + 4, 0x24080001); // addiu t0, zero, 1
  bus->code_generation++;
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry == nullptr, "changed words clear the JIT entry");
  check(block->jit_state == JitState::None,
        "changed words reset the JIT state");

  // A mapping change discards compiled code even when the words are unchanged.
  cpu_run_until(&machine->cpu, bus, cache,
                machine->cpu.cycles_total + hot_budget, {});
  check(block->jit_state == JitState::Compiled,
        "block recompiles after the change");
  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry == nullptr, "mapping change clears the JIT entry");
  check(block->jit_state == JitState::None,
        "mapping change resets the JIT state");

  machine_reset(machine);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry == nullptr, "reset clears the JIT entry");
  check(block->jit_state == JitState::None, "reset resets the JIT state");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_debugger_write_invalidates_jit() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  DebugServer* server =
      debug_server_create(arena, machine, DebugServerConfig{});

  u32 pc = 0x00100E00;
  bus_write32(bus, pc + 0, 0x24080003); // addiu t0, zero, 3
  write_jump(machine, pc + 4, pc);
  bus_write32(bus, pc + 8, 0); // delay-slot nop
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 3, "debugger write block built");

  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "debugger write JIT created");
  reset_cpu_for_program(machine, pc);
  cpu_run_until(
      &machine->cpu, bus, cache,
      machine->cpu.cycles_total + (u64)BLOCK_JIT_HOT_THRESHOLD * 4u + 20u, {});
  check(block->jit_state == JitState::Compiled,
        "debugger write block compiled first");
  check(machine->cpu.gpr[8] == 3, "original words execute before the patch");

  // Patch the first instruction through the debug write path, addiu t0, 7.
  u8 patched[4] = {0x07, 0x00, 0x08, 0x24};
  u32 generation = bus->code_generation;
  check(debug_server_write_memory(server, pc, 4, patched),
        "debugger write succeeds");
  check(bus->code_generation == generation + 1,
        "debugger write bumps code generation");

  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block->jit_entry == nullptr,
        "patched words discard the compiled block");

  reset_cpu_for_program(machine, pc);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total + 200, {});
  check(machine->cpu.gpr[8] == 7,
        "patched words execute after scheduled resume");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_span_reclaim_churn() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  // Two loop blocks that repeatedly enter the compiled cache.
  u32 pc_a = 0x00100000;
  bus_write32(bus, pc_a + 0, 0x25080001); // addiu t0, t0, 1
  write_jump(machine, pc_a + 4, pc_a);
  bus_write32(bus, pc_a + 8, 0); // delay-slot nop

  u32 pc_b = 0x00105584;
  bus_write32(bus, pc_b + 0, 0x3C091F80); // lui t1, 0x1F80
  bus_write32(bus, pc_b + 4, 0x35291070); // ori t1, t1, 0x1070
  bus_write32(bus, pc_b + 8,
              0x8D280000); // lw t0, 0(t1) -- I_STAT, patches once
  write_jump(machine, pc_b + 12, pc_b);
  bus_write32(bus, pc_b + 16, 0); // delay-slot nop

  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "span churn JIT created");

  // Repeated entries without eviction must not recompile either block.
  for (int round = 0; round < 24; round++) {
    u32 pc = (round % 2 == 0) ? pc_a : pc_b;
    reset_cpu_for_program(machine, pc);
    cpu_run_until(&machine->cpu, bus, cache,
                  machine->cpu.cycles_total +
                      (u64)BLOCK_JIT_HOT_THRESHOLD * 16u + 100u,
                  {});
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr && block->pc == pc,
          "churn block resident after eviction rounds");
    check(block->jit_entry != nullptr,
          "churn block still compiles after evictions");
  }
  check(jit_compile_count(cache->jit) == 2,
        "loop blocks stay compiled across entries without churn");
  if (bus->fastmem_base != nullptr) {
    check(jit_patch_count(cache->jit) > 0,
          "patched callsite survives reclaim cycles");
  }

  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_a != nullptr && block_b != nullptr, "churn blocks present");
  void* const a_span = block_a->jit_span_rx;
  void* const b_entry = block_b->jit_entry;
  void* const b_span = block_b->jit_span_rx;
  u64 const patches_before_evict = jit_patch_count(cache->jit);
  check(a_span != nullptr && b_entry != nullptr && b_span != nullptr,
        "churn blocks start compiled with spans");

  // Force the next allocation to evict block A. The builder retires A's span
  // and removes it from the compiled list while leaving block B untouched.
  cache->free_block = BLOCK_NO_INDEX;
  cache->evict_cursor = (u16)(block_a - cache->blocks);
  u32 const pc_c = 0x00106000;
  bus_write32(bus, pc_c + 0, 0x250A0001); // addiu t2, t2, 1
  write_jump(machine, pc_c + 4, pc_c);
  bus_write32(bus, pc_c + 8, 0);
  CachedBlock* recycled = code_cache_lookup(cache, bus, pc_c, nullptr, 0);
  check(recycled == block_a, "eviction reuses the selected block slot");
  check(recycled->pc == pc_c && recycled->jit_entry == nullptr &&
            recycled->jit_span_rx == nullptr &&
            recycled->compiled_index == BLOCK_NO_INDEX,
        "evicted block drops compiled state");
  check(block_b->jit_entry == b_entry && block_b->jit_span_rx == b_span &&
            block_b->compiled_index != BLOCK_NO_INDEX,
        "unrelated block keeps its compiled span across eviction");
  check(cache->compiled_count == 1,
        "evicted block leaves the compiled list");

  check(code_cache_compile_jit(cache, bus, recycled),
        "recycled block compiles");
  void* const c_span = recycled->jit_span_rx;
  check(c_span != nullptr && jit_compile_count(cache->jit) == 3,
        "recycled block gets a fresh span");

  // A session boundary reclaims the retired span and compacts the registry;
  // surviving blocks keep their entry/span identity and still execute.
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(block_b->jit_entry == b_entry && block_b->jit_span_rx == b_span &&
            recycled->jit_span_rx == c_span && cache->compiled_count == 2,
        "reclaim compacts spans without moving surviving blocks");
  check_jit_block(machine, recycled, pc_c, "reclaimed block executes");
  check_jit_block(machine, block_b, pc_b, "reclaim survivor block executes");
  if (bus->fastmem_base != nullptr) {
    check(jit_patch_count(cache->jit) == patches_before_evict,
          "reclaim keeps surviving patched callsites");
  }

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_fastmem_patch() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  if (bus->fastmem_base != nullptr) {
    if (cache->jit == nullptr) {
      cache->jit = jit_create(machine->persistent);
    }
    check(cache->jit != nullptr, "fastmem patch JIT created");

    // A dynamic load from I_STAT lands in a guard page on the first run.
    u32 pc = 0x00100D00;
    bus_write32(bus, pc + 0, 0x3C081F80); // lui t0, 0x1F80
    bus_write32(bus, pc + 4, 0x35081070); // ori t0, t0, 0x1070
    bus_write32(bus, pc + 8, 0x8D090000); // lw t1, 0(t0)
    bus_write32(bus, pc + 12, 0);
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "fastmem patch block built");
    void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(entry != nullptr, "fastmem patch block compiled");
    block->jit_entry = entry;
    block->jit_state = JitState::Compiled;

    u64 patches = jit_patch_count(cache->jit);
    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    u32 first_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    Cpu first_cpu = machine->cpu;
    check(jit_patch_count(cache->jit) == patches + 1,
          "first I/O fault patches once");

    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    u32 second_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    check(jit_patch_count(cache->jit) == patches + 1,
          "patched I/O callsite does not fault again");
    check(second_cycles == first_cycles, "patched I/O cycles stay stable");
    check_cpu_same(&first_cpu, &machine->cpu, "patched I/O state stays stable");

    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    u64 start_cycles = machine->cpu.cycles_total;
    cpu_run_block(&machine->cpu, bus, block);
    check_cpu_same(&first_cpu, &machine->cpu,
                   "patched I/O matches the interpreter");
    check(first_cycles == (u32)(machine->cpu.cycles_total - start_cycles),
          "patched I/O cycles match the interpreter");

    // A pure flush with unchanged words keeps the compiled block and its
    // patched callsite; changed words drop the compiled code.
    bus->code_generation++;
    CachedBlock* same = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(same == block, "pure flush reuses the block");
    check(block->jit_entry == entry, "pure flush keeps the patched code");
    bus_write32(bus, pc + 8, 0x8D090004); // lw t1, 4(t0)
    bus->code_generation++;
    same = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(same == block, "changed words reuse the block slot");
    check(block->jit_entry == nullptr, "changed words drop the patched code");

    // The faulted guest PC is marked, so the rebuilt block takes the
    // checked path instead of faulting again.
    void* checked_entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(checked_entry != nullptr, "slow-PC block compiled");
    u64 checked_patches = jit_patch_count(cache->jit);
    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    (void)((u32 (*)(Cpu*, Bus*, CodeCache*, u64))checked_entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    check(jit_patch_count(cache->jit) == checked_patches,
          "slow-PC mark avoids a refault");

    // A mapping change clears the marks, so the fresh block faults once.
    bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
    cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
    CachedBlock* rebuilt = code_cache_lookup(cache, bus, pc, nullptr, 0);
    void* refault_entry = cache->jit->compile(cache->jit->ctx, bus, rebuilt);
    check(refault_entry != nullptr, "post-map-change block compiled");
    u64 refault_patches = jit_patch_count(cache->jit);
    reset_cpu_for_program(machine, pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    (void)((u32 (*)(Cpu*, Bus*, CodeCache*, u64))refault_entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    check(jit_patch_count(cache->jit) == refault_patches + 1,
          "mapping change clears the slow-PC mark");

    // A device store faults, patches, applies once, and stops the block.
    u32 store_pc = 0x00100D40;
    bus_write32(bus, store_pc + 0, 0x3C081F80);  // lui t0, 0x1F80
    bus_write32(bus, store_pc + 4, 0x35081074);  // ori t0, t0, 0x1074
    bus_write32(bus, store_pc + 8, 0x24090000);  // addiu t1, zero, 0
    bus_write32(bus, store_pc + 12, 0xAD090000); // sw t1, 0(t0)
    bus_write32(bus, store_pc + 16, 0x240A1234); // addiu t2, zero, 0x1234
    CachedBlock* store_block =
        code_cache_lookup(cache, bus, store_pc, nullptr, 0);
    check(store_block != nullptr, "fastmem store block built");
    void* store_entry = cache->jit->compile(cache->jit->ctx, bus, store_block);
    check(store_entry != nullptr, "fastmem store block compiled");

    u64 store_patches = jit_patch_count(cache->jit);
    reset_cpu_for_program(machine, store_pc);
    bus->fault = false;
    cache->jit->bind(cache->jit->ctx, bus);
    u32 store_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))store_entry)(
        &machine->cpu, bus, nullptr, 0);
    cache->jit->unbind(cache->jit->ctx);
    check(jit_patch_count(cache->jit) == store_patches + 1,
          "first device store patches once");
    check(bus->immediate, "patched device store sets immediate");
    check(machine->cpu.gpr[10] == 0, "patched device store stops the block");
    Cpu store_cpu = machine->cpu;

    reset_cpu_for_program(machine, store_pc);
    bus->fault = false;
    u32 store_block_cycles = cpu_run_block(&machine->cpu, bus, store_block);
    check_cpu_same(&store_cpu, &machine->cpu,
                   "patched device store matches the interpreter");
    check(store_cycles == store_block_cycles,
          "patched device store cycles match the interpreter");
  }
  machine_destroy(machine);
  arena_destroy(arena);
}

struct CountingDevice {
  u32 writes;
  u32 value;
  u32 width;
};

static u32 counting_device_read(void*, u32, u32) { return 0; }

static void counting_device_write(void* ctx, u32, u32 value, u32 width) {
  CountingDevice* device = (CountingDevice*)ctx;
  device->writes++;
  device->value = value;
  device->width = width;
}

static void run_jit_entry_once(Machine* machine, void* entry, u32 pc,
                               u32* out_cycles) {
  CodeCache* cache = &machine->cache;
  reset_cpu_for_program(machine, pc);
  machine->bus.fault = false;
  machine->bus.immediate = false;
  if (cache->jit->bind != nullptr) {
    cache->jit->bind(cache->jit->ctx, &machine->bus);
  }
  *out_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
      &machine->cpu, &machine->bus, nullptr, 0);
  if (cache->jit->unbind != nullptr) {
    cache->jit->unbind(cache->jit->ctx);
  }
}

void test_jit_fastmem_faults() {
  Arena* arena = arena_create(64 << 20);
  u32 bios_word = 0xDEADBEEFu;
  MachineConfig config{
      .bios = (u8 const*)&bios_word,
      .bios_len = (iz)sizeof(bios_word),
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  if (bus->fastmem_base == nullptr) {
    machine_destroy(machine);
    arena_destroy(arena);
    return;
  }
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "fastmem faults JIT created");

  // The first valid scratchpad access faults through the window guard,
  // patches once to the direct host-pointer stub, and still matches the
  // interpreter's architectural state and cycles.
  u32 scratch_pc = 0x00100E00;
  bus_write32(bus, 0x1F800000, 0x11223344u);
  bus_write32(bus, scratch_pc + 0, 0x3C081F80); // lui t0, 0x1F80
  bus_write32(bus, scratch_pc + 4, 0x8D090000); // lw t1, 0(t0)
  bus_write32(bus, scratch_pc + 8, 0); // nop so the load commits immediately
  CachedBlock* block = code_cache_lookup(cache, bus, scratch_pc, nullptr, 0);
  check(block != nullptr, "fastmem scratch block built");
  void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem scratch block compiled");
  u64 patches = jit_patch_count(cache->jit);
  u32 jit_cycles = 0;
  run_jit_entry_once(machine, entry, scratch_pc, &jit_cycles);
  Cpu jit_cpu = machine->cpu;
  check(jit_patch_count(cache->jit) == patches + 1,
        "first scratchpad access patches once");
  check(jit_cpu.gpr[9] == 0x11223344u, "scratchpad value loaded");
  check_jit_matches_block_prefix(machine, block, &jit_cpu, jit_cycles,
                                 scratch_pc,
                                 "patched scratchpad matches interpreter");

  run_jit_entry_once(machine, entry, scratch_pc, &jit_cycles);
  check(jit_patch_count(cache->jit) == patches + 1,
        "patched scratchpad callsite converges");

  // A BIOS store faults on the read-only view, patches once, and the checked
  // path discards the write without changing the ROM image.
  u32 bios_pc = 0x00100E40;
  bus_write32(bus, bios_pc + 0, 0x3C081FC0);  // lui t0, 0x1FC0
  bus_write32(bus, bios_pc + 4, 0x24091111);  // addiu t1, zero, 0x1111
  bus_write32(bus, bios_pc + 8, 0xAD090000);  // sw t1, 0(t0)
  bus_write32(bus, bios_pc + 12, 0x8D0A0000); // lw t2, 0(t0)
  block = code_cache_lookup(cache, bus, bios_pc, nullptr, 0);
  check(block != nullptr, "fastmem BIOS store block built");
  entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem BIOS store block compiled");
  patches = jit_patch_count(cache->jit);
  run_jit_entry_once(machine, entry, bios_pc, &jit_cycles);
  Cpu bios_cpu = machine->cpu;
  check(jit_patch_count(cache->jit) == patches + 1,
        "first BIOS store fault patches once");
  check(bus_read32(bus, 0x1FC00000) == 0xDEADBEEFu,
        "BIOS store leaves the image unchanged");
  check_jit_matches_block_prefix(machine, block, &bios_cpu, jit_cycles, bios_pc,
                                 "patched BIOS store matches interpreter");

  // A misaligned access takes the checked path before any host access, so it
  // never patches the slot and raises AdEL with BADVADDR.
  u32 misaligned_pc = 0x00100E80;
  bus_write32(bus, misaligned_pc + 0, 0x3C080010);  // lui t0, 0x0010
  bus_write32(bus, misaligned_pc + 4, 0x35080081);  // ori t0, t0, 0x0081
  bus_write32(bus, misaligned_pc + 8, 0x8D090000);  // lw t1, 0(t0)
  bus_write32(bus, misaligned_pc + 12, 0x240A0001); // addiu t2, zero, 1
  block = code_cache_lookup(cache, bus, misaligned_pc, nullptr, 0);
  check(block != nullptr, "fastmem misaligned block built");
  entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem misaligned block compiled");
  patches = jit_patch_count(cache->jit);
  run_jit_entry_once(machine, entry, misaligned_pc, &jit_cycles);
  Cpu misaligned_cpu = machine->cpu;
  check(jit_patch_count(cache->jit) == patches,
        "misaligned access does not patch");
  check((misaligned_cpu.cop0[COP0_CAUSE] & 0x7Cu) == (EXC_ADEL << 2),
        "misaligned load raises AdEL");
  check(misaligned_cpu.cop0[COP0_BADVADDR] == 0x00100081u,
        "misaligned load records BADVADDR");
  check_jit_matches_block_prefix(machine, block, &misaligned_cpu, jit_cycles,
                                 misaligned_pc,
                                 "misaligned load matches interpreter");

  // KSEG2 is unmapped: the first access patches and the checked path raises
  // DBE instead of aliasing RAM.
  u32 kseg2_pc = 0x00100EC0;
  bus_write32(bus, kseg2_pc + 0, 0x3C08C000); // lui t0, 0xC000
  bus_write32(bus, kseg2_pc + 4, 0x8D090000); // lw t1, 0(t0)
  bus_write32(bus, kseg2_pc + 8, 0x240A0001); // addiu t2, zero, 1
  block = code_cache_lookup(cache, bus, kseg2_pc, nullptr, 0);
  check(block != nullptr, "fastmem KSEG2 block built");
  entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem KSEG2 block compiled");
  patches = jit_patch_count(cache->jit);
  run_jit_entry_once(machine, entry, kseg2_pc, &jit_cycles);
  Cpu kseg2_cpu = machine->cpu;
  bool jit_fault = bus->fault;
  check(jit_patch_count(cache->jit) == patches + 1,
        "first KSEG2 fault patches once");
  check((kseg2_cpu.cop0[COP0_CAUSE] & 0x7Cu) == (EXC_DBE << 2),
        "KSEG2 load raises DBE");
  check_jit_matches_block_prefix(machine, block, &kseg2_cpu, jit_cycles,
                                 kseg2_pc, "KSEG2 load matches interpreter");
  check(jit_fault == bus->fault && bus->fault,
        "KSEG2 fault matches interpreter");

  // A registered device store faults, patches, and reaches the device exactly
  // once per guest store even when the block is retried.
  CountingDevice device{};
  check(bus_register(bus, 0x1F804000, 0x100, counting_device_read,
                     counting_device_write, &device, RegionKind::OnDie),
        "counting device registered");
  u32 store_pc = 0x00100F00;
  bus_write32(bus, store_pc + 0, 0x3C081F80);  // lui t0, 0x1F80
  bus_write32(bus, store_pc + 4, 0x35084000);  // ori t0, t0, 0x4000
  bus_write32(bus, store_pc + 8, 0x24091234);  // addiu t1, zero, 0x1234
  bus_write32(bus, store_pc + 12, 0xAD090000); // sw t1, 0(t0)
  bus_write32(bus, store_pc + 16, 0x240A5678); // addiu t2, zero, 0x5678
  block = code_cache_lookup(cache, bus, store_pc, nullptr, 0);
  check(block != nullptr, "fastmem device store block built");
  entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check(entry != nullptr, "fastmem device store block compiled");
  patches = jit_patch_count(cache->jit);
  run_jit_entry_once(machine, entry, store_pc, &jit_cycles);
  Cpu store_cpu = machine->cpu;
  bool jit_immediate = bus->immediate;
  check(jit_patch_count(cache->jit) == patches + 1,
        "first device store fault patches once");
  check(device.writes == 1 && device.value == 0x1234u && device.width == 4,
        "faulting store reaches the device once");
  check(store_cpu.gpr[10] == 0, "device store stops the block");
  check(jit_immediate, "device store sets immediate");
  check_jit_matches_block_prefix(machine, block, &store_cpu, jit_cycles,
                                 store_pc,
                                 "patched device store matches interpreter");
  check(device.writes == 2, "interpreter device store reaches the device once");

  device.writes = 0;
  run_jit_entry_once(machine, entry, store_pc, &jit_cycles);
  check(jit_patch_count(cache->jit) == patches + 1,
        "patched device store does not fault again");
  check(device.writes == 1 && device.value == 0x1234u,
        "patched device store applies once per execution");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_selective_invalidation() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "selective invalidation JIT created");

  // Establish the initial JIT generations before compiling test blocks
  // manually.
  reset_cpu_for_program(machine, 0x00100000);
  cpu_run_until(&machine->cpu, bus, cache, 0, {});

  u32 const pc_a = 0x00102000;
  bus_write32(bus, pc_a + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc_a + 4, pc_a);
  bus_write32(bus, pc_a + 8, 0);
  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  check(block_a != nullptr && code_cache_compile_jit(cache, bus, block_a),
        "selective invalidation first block compiled");

  u32 const pc_b = 0x00102400;
  bus_write32(bus, pc_b + 0, 0x3C081F80); // lui t0, 0x1F80
  bus_write32(bus, pc_b + 4, 0x35081070); // ori t0, t0, 0x1070
  bus_write32(bus, pc_b + 8, 0x8D090000); // lw t1, 0(t0)
  write_jump(machine, pc_b + 12, pc_b);
  bus_write32(bus, pc_b + 16, 0);
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_b != nullptr && block_b != block_a,
        "selective invalidation second block built");
  check(code_cache_compile_jit(cache, bus, block_b),
        "selective invalidation second block compiled");

  void* b_entry = block_b->jit_entry;
  void* b_chain_entry = block_b->jit_chain_entry;
  u32 cycles = 0;
  run_jit_entry_once(machine, b_entry, pc_b, &cycles);
  u64 patches_after_first = jit_patch_count(cache->jit);
  if (bus->fastmem_base != nullptr) {
    check(patches_after_first > 0,
          "unchanged block patches a fastmem callsite");
  }

  // Change only block A's word and advance the code generation.
  bus_write32(bus, pc_a + 0, 0x24080002); // addiu t0, zero, 2
  bus->code_generation++;
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});

  check(block_a->jit_entry == nullptr, "changed block JIT entry retired");
  check(block_a->jit_chain_entry == nullptr,
        "changed block chain entry retired");
  check(block_a->jit_span_rx == nullptr, "changed block span pointer retired");
  check(block_a->jit_state == JitState::None,
        "changed block state reset for rebuild");
  check(block_b->jit_entry == b_entry,
        "unchanged block keeps its compiled entry");
  check(block_b->jit_chain_entry == b_chain_entry,
        "unchanged block keeps its chain entry");
  check(block_b->jit_span_rx != nullptr, "unchanged block keeps its span");
  check(block_b->jit_state == JitState::Compiled,
        "unchanged block stays compiled");
  if (bus->fastmem_base != nullptr) {
    check(jit_patch_count(cache->jit) == patches_after_first,
          "unchanged block keeps its patched callsites");
  }

  run_jit_entry_once(machine, b_entry, pc_b, &cycles);
  if (bus->fastmem_base != nullptr) {
    check(jit_patch_count(cache->jit) == patches_after_first,
          "unchanged block does not re-fault after invalidation");
  }

  CachedBlock* rebuilt_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  check(rebuilt_a != nullptr && rebuilt_a->jit_entry == nullptr,
        "changed block rebuilds cold");
  check(code_cache_compile_jit(cache, bus, rebuilt_a),
        "changed block recompiles");
  run_jit_entry_once(machine, rebuilt_a->jit_entry, pc_a, &cycles);
  check(machine->cpu.gpr[8] == 2, "changed block executes its new word");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_chain_compiles_successor() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "chain compile JIT created");

  u32 const pc_a = 0x00103000;
  u32 const pc_b = 0x00103400;
  bus_write32(bus, pc_a + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc_a + 4, pc_b);
  bus_write32(bus, pc_a + 8, 0);
  bus_write32(bus, pc_b + 0, 0x24090002); // addiu t1, zero, 2
  write_jump(machine, pc_b + 4, pc_b);
  bus_write32(bus, pc_b + 8, 0);

  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  check(block_a != nullptr && code_cache_compile_jit(cache, bus, block_a),
        "chain compile first block compiled");
  u64 const compiles_before = jit_compile_count(cache->jit);
  check(compiles_before == 1, "chain compile starts with one compiled block");

  reset_cpu_for_program(machine, pc_a);
  bus->fault = false;
  bus->immediate = false;
  cache->jit->bind(cache->jit->ctx, bus);
  (void)((u32 (*)(Cpu*, Bus*, CodeCache*, u64))block_a->jit_entry)(
      &machine->cpu, bus, cache, 100);
  cache->jit->unbind(cache->jit->ctx);

  check(jit_compile_count(cache->jit) == compiles_before + 1,
        "chain resolver compiles an uncompiled successor");
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_b != nullptr && block_b->jit_entry != nullptr,
        "successor has a compiled entry");
  check(machine->cpu.gpr[9] == 2,
        "chain resolver enters the freshly compiled successor");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_chain_interrupt_boundary() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "chain interrupt JIT created");

  u32 const pc_a = 0x00104000;
  u32 const pc_b = 0x00104400;
  bus_write32(bus, pc_a + 0, 0x24080001); // addiu t0, zero, 1
  write_jump(machine, pc_a + 4, pc_b);
  bus_write32(bus, pc_a + 8, 0);
  bus_write32(bus, pc_b + 0, 0x24090002); // addiu t1, zero, 2
  write_jump(machine, pc_b + 4, pc_b);
  bus_write32(bus, pc_b + 8, 0);

  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_a != nullptr && block_b != nullptr,
        "chain interrupt blocks built");
  check(code_cache_compile_jit(cache, bus, block_a) &&
            code_cache_compile_jit(cache, bus, block_b),
        "chain interrupt blocks compiled");

  reset_cpu_for_program(machine, pc_a);
  machine->cpu.irq_pending = 1;
  bus->fault = false;
  bus->immediate = false;
  cache->jit->bind(cache->jit->ctx, bus);
  (void)((u32 (*)(Cpu*, Bus*, CodeCache*, u64))block_a->jit_entry)(
      &machine->cpu, bus, cache, 100);
  cache->jit->unbind(cache->jit->ctx);

  check(machine->cpu.gpr[9] == 0,
        "pending interrupt prevents chaining into the successor");
  check(machine->cpu.pc == pc_b,
        "chain boundary leaves the successor pc for the runner");

  // The runner now takes the pending interrupt before the successor executes.
  machine->cpu.cop0[COP0_SR] = SR_IEC | CAUSE_IP2;
  machine->cpu.cop0[COP0_CAUSE] = CAUSE_IP2;
  u64 const deadline = machine->cpu.cycles_total + 1;
  cpu_run_until(&machine->cpu, bus, cache, deadline, {});
  check(machine->cpu.cop0[COP0_EPC] == pc_b,
        "runner takes the interrupt at the chain boundary EPC");
  check(machine->cpu.gpr[9] == 0, "interrupted successor does not execute");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_fastmem_single_step(bool fastmem) {
  Arena* arena = arena_create(64 << 20);
  u32 bios_word = 0xDEADBEEFu;
  MachineConfig config{
      .bios = (u8 const*)&bios_word,
      .bios_len = (iz)sizeof(bios_word),
      .fastmem = fastmem,
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  if (cache->jit == nullptr) {
    cache->jit = jit_create(machine->persistent);
  }
  check_mode(cache->jit != nullptr, fastmem, "single-step JIT created");

  u32 pc = 0x00100E00;
  bus_write32(bus, 0x00100080, 0xCAFEBABEu);
  bus_write32(bus, pc + 0, 0x3C080010);  // lui t0, 0x0010
  bus_write32(bus, pc + 4, 0x35080080);  // ori t0, t0, 0x80
  bus_write32(bus, pc + 8, 0x24091234);  // addiu t1, zero, 0x1234
  bus_write32(bus, pc + 12, 0xAD090000); // sw t1, 0(t0)
  bus_write32(bus, pc + 16, 0x8D0A0000); // lw t2, 0(t0)
  bus_write32(bus, pc + 20, 0x3C0B1F80); // lui t3, 0x1F80
  bus_write32(bus, pc + 24, 0x8D6C1070); // lw t4, 0x1070(t3)
  bus_write32(bus, pc + 28, 0x3C0D1FC0); // lui t5, 0x1FC0
  bus_write32(bus, pc + 32, 0x8DAE0000); // lw t6, 0(t5)
  bus_write32(bus, pc + 36, 0x014C7821); // addu t7, t2, t4
  bus_write32(bus, pc + 40, 0);          // nop

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check_mode(block != nullptr && block->count >= 10, fastmem,
             "single-step block built");
  void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
  check_mode(entry != nullptr, fastmem, "single-step block compiled");

  reset_cpu_for_program(machine, pc);
  bus->fault = false;
  cache->jit->bind(cache->jit->ctx, bus);
  u32 jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
      &machine->cpu, bus, nullptr, 0);
  cache->jit->unbind(cache->jit->ctx);
  Cpu jit_cpu = machine->cpu;

  // The JIT stops at the first access that cannot take the direct path. Run
  // the block interpreter over the same op prefix and compare.
  check_jit_matches_block_prefix(machine, block, &jit_cpu, jit_cycles, pc,
                                 "fastmem JIT matches the block runner");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_fastmem_single_step() {
  test_jit_fastmem_single_step(false);
  test_jit_fastmem_single_step(true);
}

void test_jit_memory_differential() {
  Arena* arena = arena_create(64 << 20);
  constexpr iz BIOS_TEST_SIZE = 0x70004;
  u8* bios_image = push_array(arena, u8, BIOS_TEST_SIZE);
  mem_zero(bios_image, BIOS_TEST_SIZE);
  u32 bios_word = 0xDEADBEEFu;
  u32 dev2_word = 0x13572468u;
  mem_copy(bios_image, &bios_word, (iz)sizeof(bios_word));
  mem_copy(bios_image + 0x70000, &dev2_word, (iz)sizeof(dev2_word));
  MachineConfig config{
      .bios = bios_image,
      .bios_len = BIOS_TEST_SIZE,
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  // RAM store, load, and a dependent read.
  u32 pc = 0x00100800;
  bus_write32(bus, pc + 0, 0x3C080010);  // lui t0, 0x0010
  bus_write32(bus, pc + 4, 0x35080080);  // ori t0, t0, 0x0080
  bus_write32(bus, pc + 8, 0x24091234);  // addiu t1, zero, 0x1234
  bus_write32(bus, pc + 12, 0xAD090000); // sw t1, 0(t0)
  bus_write32(bus, pc + 16, 0x8D0A0000); // lw t2, 0(t0)
  bus_write32(bus, pc + 20, 0x014A5821); // addu t3, t2, t2
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr, "jit RAM block built");
  check_jit_block(machine, block, pc, "jit RAM load/store matches");

  // Misaligned load takes the checked path and raises AdEL.
  u32 misaligned = 0x00100840;
  bus_write32(bus, misaligned + 0, 0x3C080010); // lui t0, 0x0010
  bus_write32(bus, misaligned + 4, 0x35080081); // ori t0, t0, 0x0081
  bus_write32(bus, misaligned + 8, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, misaligned, nullptr, 0);
  check(block != nullptr, "jit misaligned block built");
  check_jit_block(machine, block, misaligned, "jit misaligned load matches");

  // The KUSEG hole and KSEG2 must fault, not alias RAM.
  u32 const hole_bases[] = {0x20000000, 0x40000000, 0x60000000, 0xC0000000};
  for (u32 i = 0; i < countof(hole_bases); i++) {
    u32 hole = 0x00100880 + i * 0x40;
    bus_write32(bus, hole + 0, 0x3C080000 | (hole_bases[i] >> 16)); // lui t0
    bus_write32(bus, hole + 4, 0x8D090000); // lw t1, 0(t0)
    block = code_cache_lookup(cache, bus, hole, nullptr, 0);
    check(block != nullptr, "jit hole block built");
    check_jit_block(machine, block, hole, "jit hole load matches");
  }

  // A store to the KUSEG hole raises DBE rather than writing RAM.
  u32 hole_store = 0x00100980;
  bus_write32(bus, hole_store + 0, 0x3C082000); // lui t0, 0x2000
  bus_write32(bus, hole_store + 4, 0x24090001); // addiu t1, zero, 1
  bus_write32(bus, hole_store + 8, 0xAD090000); // sw t1, 0(t0)
  block = code_cache_lookup(cache, bus, hole_store, nullptr, 0);
  check(block != nullptr, "jit hole store block built");
  check_jit_block(machine, block, hole_store, "jit hole store matches");

  // BIOS and scratchpad reads use the JIT fastmem/scratch paths. Both sample
  // nonzero data so an omitted load cannot pass.
  u32 bios = 0x001009C0;
  bus_write32(bus, bios + 0, 0x3C081FC0); // lui t0, 0x1FC0
  bus_write32(bus, bios + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, bios, nullptr, 0);
  check(block != nullptr, "jit BIOS block built");
  check_jit_block(machine, block, bios, "jit BIOS read matches");
  check(machine->cpu.gpr[9] == 0xDEADBEEFu, "jit BIOS read loads ROM data");

  u32 scratch = 0x00100A00;
  bus_write32(bus, 0x1F800000u, 0x13572468u);
  bus_write32(bus, scratch + 0, 0x3C081F80); // lui t0, 0x1F80
  bus_write32(bus, scratch + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, scratch, nullptr, 0);
  check(block != nullptr, "jit scratch block built");
  check_jit_block(machine, block, scratch, "jit scratch read matches");
  check(machine->cpu.gpr[9] == 0x13572468u,
        "jit scratch read loads scratchpad data");

  // The scratch tail faults even though it shares the host page, and the
  // KSEG1 alias is a guard.
  u32 scratch_tail = 0x00100A20;
  bus_write32(bus, scratch_tail + 0, 0x3C081F80); // lui t0, 0x1F80
  bus_write32(bus, scratch_tail + 4, 0x35080400); // ori t0, t0, 0x400
  bus_write32(bus, scratch_tail + 8, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, scratch_tail, nullptr, 0);
  check(block != nullptr, "jit scratch tail block built");
  check_jit_block(machine, block, scratch_tail, "jit scratch tail faults");

  u32 scratch_kseg1 = 0x00100A60;
  bus_write32(bus, scratch_kseg1 + 0, 0x3C08BF80); // lui t0, 0xBF80
  bus_write32(bus, scratch_kseg1 + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, scratch_kseg1, nullptr, 0);
  check(block != nullptr, "jit KSEG1 scratch block built");
  check_jit_block(machine, block, scratch_kseg1, "jit KSEG1 scratch faults");

  // LWL/LWR merge against the pending load, which stays on the C helper.
  bus_write32(bus, 0x00100080, 0x11223344);
  u32 lwl = 0x00100A40;
  bus_write32(bus, lwl + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, lwl + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, lwl + 8, 0x89280003); // lwl t0, 3(t1)
  write_jump(machine, lwl + 12, lwl);
  bus_write32(bus, lwl + 16, 0);
  block = code_cache_lookup(cache, bus, lwl, nullptr, 0);
  check(block != nullptr, "jit lwl block built");
  check_jit_block(machine, block, lwl, "jit lwl merge-base matches");

  u32 lwr = 0x00100A80;
  bus_write32(bus, lwr + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, lwr + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, lwr + 8, 0x99280000); // lwr t0, 0(t1)
  write_jump(machine, lwr + 12, lwr);
  bus_write32(bus, lwr + 16, 0);
  block = code_cache_lookup(cache, bus, lwr, nullptr, 0);
  check(block != nullptr, "jit lwr block built");
  check_jit_block(machine, block, lwr, "jit lwr merge-base matches");

  // KSEG0 and KSEG1 RAM aliases are direct window accesses.
  u32 const alias_bases[] = {0x80100000u, 0xA0100000u};
  for (u32 i = 0; i < countof(alias_bases); i++) {
    u32 alias = 0x00100AC0 + i * 0x40;
    u32 base = alias_bases[i];
    bus_write32(bus, alias + 0,
                0x3C080000u | (base >> 16));  // lui t0, base >> 16
    bus_write32(bus, alias + 4, 0x35080080);  // ori t0, t0, 0x80
    bus_write32(bus, alias + 8, 0x24091234);  // addiu t1, zero, 0x1234
    bus_write32(bus, alias + 12, 0xAD090000); // sw t1, 0(t0)
    bus_write32(bus, alias + 16, 0x8D0A0000); // lw t2, 0(t0)
    bus_write32(bus, alias + 20, 0x014A5821); // addu t3, t2, t2
    block = code_cache_lookup(cache, bus, alias, nullptr, 0);
    check(block != nullptr, "jit segment alias block built");
    check_jit_block(machine, block, alias, "jit segment alias matches");
  }

  // The RAM mirror above 2 MiB reads the window alias, not the low bank.
  bus_write32(bus, 0x00000020, 0xCAFEBABEu);
  u32 mirror = 0x00100B40;
  bus_write32(bus, mirror + 0, 0x3C080060); // lui t0, 0x0060
  bus_write32(bus, mirror + 4, 0x8D090020); // lw t1, 0x20(t0)
  block = code_cache_lookup(cache, bus, mirror, nullptr, 0);
  check(block != nullptr, "jit RAM mirror block built");
  check_jit_block(machine, block, mirror, "jit RAM mirror matches");
  check(machine->cpu.gpr[9] == 0xCAFEBABEu,
        "jit RAM mirror loads the window alias");

  // KSEG1 BIOS reads and discarded BIOS stores.
  u32 bios_alias = 0x00100B80;
  bus_write32(bus, bios_alias + 0, 0x3C08BFC0); // lui t0, 0xBFC0
  bus_write32(bus, bios_alias + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, bios_alias, nullptr, 0);
  check(block != nullptr, "jit KSEG1 BIOS block built");
  check_jit_block(machine, block, bios_alias, "jit KSEG1 BIOS read matches");

  u32 bios_store = 0x00100BC0;
  bus_write32(bus, bios_store + 0, 0x3C081FC0);  // lui t0, 0x1FC0
  bus_write32(bus, bios_store + 4, 0x24091111);  // addiu t1, zero, 0x1111
  bus_write32(bus, bios_store + 8, 0xAD090000);  // sw t1, 0(t0)
  bus_write32(bus, bios_store + 12, 0x8D0A0000); // lw t2, 0(t0)
  block = code_cache_lookup(cache, bus, bios_store, nullptr, 0);
  check(block != nullptr, "jit BIOS store block built");
  check_jit_block(machine, block, bios_store, "jit BIOS store discards");

  // The DEV2 mirror keeps the same direct BIOS path through 0x1FF00000.
  bus_write32(bus, 0x1F801010, 0x0016243Fu);
  u32 bios_mirror = 0x00100C00;
  bus_write32(bus, bios_mirror + 0, 0x3C081FF0); // lui t0, 0x1FF0
  bus_write32(bus, bios_mirror + 4, 0x8D090000); // lw t1, 0(t0)
  block = code_cache_lookup(cache, bus, bios_mirror, nullptr, 0);
  check(block != nullptr, "jit BIOS mirror block built");
  check_jit_block(machine, block, bios_mirror, "jit BIOS mirror matches");
  check(machine->cpu.gpr[9] == 0x13572468u,
        "jit DEV2 mirror loads the mapped BIOS word");
  bus_write32(bus, 0x1F801010, 0x0013243Fu);

  // A zero base register makes the address constant at compile time. Feed the
  // loaded value back through a store so both reads are observable.
  bus_write32(bus, 0x00000040, 0x13572468u);
  u32 constant = 0x00100C40;
  bus_write32(bus, constant + 0, 0x8C090040);  // lw t1, 0x40(zero)
  bus_write32(bus, constant + 4, 0x00000000);  // nop (load delay)
  bus_write32(bus, constant + 8, 0xAC090044);  // sw t1, 0x44(zero)
  bus_write32(bus, constant + 12, 0x24092222); // addiu t1, zero, 0x2222
  bus_write32(bus, constant + 16, 0x8C0A0044); // lw t2, 0x44(zero)
  block = code_cache_lookup(cache, bus, constant, nullptr, 0);
  check(block != nullptr, "jit constant address block built");
  check_jit_block(machine, block, constant, "jit constant address matches");
  check(machine->cpu.gpr[9] == 0x2222u,
        "jit constant address overwrite reaches t1");
  check(machine->cpu.gpr[10] == 0x13572468u,
        "jit constant address load value reaches t2");
  check(bus_read32(bus, 0x00000044) == 0x13572468u,
        "jit constant address store writes the loaded value");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_unaligned_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  bool const fastmem = bus->fastmem_base != nullptr;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "unaligned differential JIT created");

  u32 case_index = 0;
  auto check_block = [&](u32 pc, u32 base, u32 reg9, u32 mem_addr,
                         u32 mem_before, bool touch_mem, bool expect_patch,
                         char const* label) {
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, label);
    void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(entry != nullptr, label);
    auto prepare = [&]() {
      reset_cpu_for_program(machine, pc);
      machine->cpu.gpr[8] = base;
      machine->cpu.gpr[9] = reg9;
      bus->fault = false;
      bus->immediate = false;
      if (touch_mem) {
        bus_write32(bus, mem_addr, mem_before);
      }
    };
    prepare();
    u64 const patches_before = jit_patch_count(cache->jit);
    cache->jit->bind(cache->jit->ctx, bus);
    u32 const jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
        &machine->cpu, bus, cache, 0);
    cache->jit->unbind(cache->jit->ctx);
    Cpu const jit_cpu = machine->cpu;
    bool const jit_fault = bus->fault;
    bool const jit_immediate = bus->immediate;
    u32 const jit_mem = bus_read32(bus, mem_addr);
    if (expect_patch) {
      check(jit_patch_count(cache->jit) > patches_before, label);
    } else {
      check(jit_patch_count(cache->jit) == patches_before, label);
    }

    prepare();
    u32 const ref_cycles = cpu_run_block(&machine->cpu, bus, block);
    bool const ref_fault = bus->fault;
    bool const ref_immediate = bus->immediate;
    u32 const ref_mem = bus_read32(bus, mem_addr);
    check_cpu_same(&jit_cpu, &machine->cpu, label);
    check(jit_cycles == ref_cycles, label);
    check(jit_fault == ref_fault, label);
    check(jit_immediate == ref_immediate, label);
    check(jit_mem == ref_mem, label);
  };

  u32 const code_base = 0x001A0000;
  u32 const mem_addr = 0x00100080;
  u32 const word = 0x89ABCDEFu;
  u32 const initial_dest = 0x55AA33CCu;
  u32 const load_ops[] = {0x22u, 0x26u}; // lwl, lwr
  for (u32 op_index = 0; op_index < countof(load_ops); op_index++) {
    for (u32 align = 0; align < 4; align++) {
      for (u32 mode = 0; mode < 3; mode++) {
        u32 const pc = code_base + case_index * 0x20u;
        case_index++;
        u32 pos = pc;
        bus_write32(bus, pos, encode_i(load_ops[op_index], 8, 9, align));
        pos += 4;
        if (mode == 0) {
          bus_write32(bus, pos, encode_i(0x09, 0, 10, 1)); // immediate
        } else if (mode == 1) {
          bus_write32(bus, pos, encode_r(9, 9, 10, 0, 0x20)); // delayed read
        } else {
          bus_write32(bus, pos, encode_i(0x09, 0, 9, 0x77)); // cancel
        }
        pos += 4;
        bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
        pos += 4;
        bus_write32(bus, pos, 0);
        check_block(pc, mem_addr, initial_dest, mem_addr, word, true, false,
                    "unaligned load alignment/merge matches");
      }
    }
  }

  u32 const store_ops[] = {0x2Au, 0x2Eu}; // swl, swr
  u32 const data_values[] = {0x00000000u, 0xFFFFFFFFu, 0x89ABCDEFu,
                             0x12345678u};
  u32 const before_values[] = {0xA1B2C3D4u, 0x00000000u};
  for (u32 op_index = 0; op_index < countof(store_ops); op_index++) {
    for (u32 align = 0; align < 4; align++) {
      for (u32 d = 0; d < countof(data_values); d++) {
        u32 const before = before_values[(d + align) & 1u];
        u32 const pc = code_base + case_index * 0x20u;
        case_index++;
        u32 pos = pc;
        bus_write32(bus, pos, encode_i(store_ops[op_index], 8, 9, align));
        pos += 4;
        bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
        pos += 4;
        bus_write32(bus, pos, 0);
        check_block(pc, mem_addr, data_values[d], mem_addr, before, true, false,
                    "unaligned store merge matches");
      }
    }
  }

  // A byte-addressed access at the last bytes of a mapped RAM page still
  // touches one aligned word inside the page.
  u32 const boundary_base = 0x001FFFFCu;
  for (u32 op_index = 0; op_index < countof(load_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(load_ops[op_index], 8, 9, 3));
    pos += 4;
    bus_write32(bus, pos, encode_i(0x09, 0, 10, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, boundary_base, initial_dest, boundary_base, word, true,
                false, "unaligned page-end load matches");
  }

  // Scratchpad bytes take the guarded-window fault stub and checked helper.
  u32 const scratch_addr = 0x1F800100u;
  for (u32 op_index = 0; op_index < countof(load_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(load_ops[op_index], 8, 9, 1));
    pos += 4;
    bus_write32(bus, pos, encode_i(0x09, 0, 10, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, scratch_addr, initial_dest, scratch_addr, word, true,
                fastmem, "unaligned scratchpad load matches");
  }
  for (u32 op_index = 0; op_index < countof(store_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(store_ops[op_index], 8, 9, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, scratch_addr, word, scratch_addr, 0xA1B2C3D4u, true,
                fastmem, "unaligned scratchpad store matches");
  }

  // Unmapped KSEG2 faults at the checked aligned-word read and raises DBE.
  for (u32 op_index = 0; op_index < countof(load_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(load_ops[op_index], 8, 9, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, 0xC0000100u, initial_dest, mem_addr, word, true, fastmem,
                "unaligned KSEG2 fault matches");
  }

  // BIOS says read-only: SWL/SWR read succeeds and the store fault patches
  // to the slow helper, which discards the write.
  u32 const bios_addr = 0x1FC00010u;
  for (u32 op_index = 0; op_index < countof(store_ops); op_index++) {
    u32 const pc = code_base + case_index * 0x20u;
    case_index++;
    u32 pos = pc;
    bus_write32(bus, pos, encode_i(store_ops[op_index], 8, 9, 1));
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    check_block(pc, bios_addr, 0x76543210u, bios_addr, 0u, false, fastmem,
                "unaligned BIOS store matches");
  }

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_isolated_mode(bool fastmem) {
  Arena* arena = arena_create(64 << 20);
  MachineConfig config{
      .fastmem = fastmem,
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check_mode(cache->jit != nullptr, fastmem, "isolated-mode JIT created");

  // IS1 enables isolated i-cache data storage; TAG stays clear so code-word
  // storage is addressed. ps1_docs/system/memorycontrol.md ("FFFE0130h - BCC").
  bus_write32(bus, 0xFFFE0130, 0x00000800);
  bus_write32(bus, 0x00100080, 0x12345678u);

  // Each iteration enters isolated mode with SR.IsC, stores and loads through
  // the isolated i-cache path, leaves isolated mode, then performs a normal
  // cached-mode load from the same address. The loop makes the SR-writing and
  // cached-mode blocks hot enough for the JIT.
  u32 pc = 0x00103000;
  u32 loop_pc = pc + 12;
  u32 branch_pc = pc + 52;
  u32 branch_offset = ((loop_pc - (branch_pc + 4)) >> 2) & 0xFFFFu;
  u32 stop_pc = pc + 60;
  bus_write32(bus, pc + 0, encode_i(0x0F, 0, 10, 0xAAAA));  // lui t2, 0xAAAA
  bus_write32(bus, pc + 4, encode_i(0x0D, 10, 10, 0x5555)); // ori t2
  bus_write32(bus, pc + 8, encode_i(0x09, 0, 13, 0));       // addiu t5, 0
  bus_write32(bus, pc + 12, encode_i(0x09, 13, 13, 1));     // addiu t5, 1
  bus_write32(bus, pc + 16, encode_i(0x0F, 0, 9, 0x0001));  // lui t1, IsC
  // mtc0 t1, SR
  bus_write32(bus, pc + 20,
              (0x10u << 26) | (4u << 21) | (9u << 16) | (12u << 11));
  bus_write32(bus, pc + 24, encode_i(0x0F, 0, 8, 0x0010)); // lui t0, 0x0010
  bus_write32(bus, pc + 28, encode_i(0x0D, 8, 8, 0x0080)); // ori t0, 0x80
  bus_write32(bus, pc + 32, encode_i(0x2B, 8, 10, 0));     // sw t2, 0(t0)
  bus_write32(bus, pc + 36, encode_i(0x23, 8, 11, 0));     // lw t3, 0(t0)
  // mtc0 zero, SR
  bus_write32(bus, pc + 40, (0x10u << 26) | (4u << 21) | (12u << 11));
  bus_write32(bus, pc + 44, encode_i(0x23, 8, 12, 0));   // lw t4, 0(t0)
  bus_write32(bus, pc + 48, encode_i(0x0B, 13, 14, 80)); // sltiu t6, t5, 80
  bus_write32(bus, pc + 52, encode_i(0x05, 14, 0, branch_offset)); // bne
  bus_write32(bus, pc + 56, 0);                                    // delay slot
  bus_write32(bus, pc + 60, 0); // watch target

  reset_cpu_for_program(machine, pc);
  mem_zero(machine->cpu.icache_code, (iz)sizeof(machine->cpu.icache_code));
  mem_zero(machine->cpu.icache_tag, (iz)sizeof(machine->cpu.icache_tag));
  CpuWatch watch{&stop_pc, 1, nullptr};
  CpuRunStop stop = cpu_run_until(&machine->cpu, bus, cache, 1'000'000, watch);
  check_mode(stop == CpuRunStop::WatchPc, fastmem,
             "isolated-mode run reaches the watch pc");
  check_mode(jit_compile_count(cache->jit) > 0, fastmem,
             "isolated-mode run uses the JIT");
  check_mode(machine->cpu.gpr[11] == 0xAAAA5555u, fastmem,
             "isolated mode loads the i-cache value");
  check_mode(machine->cpu.gpr[12] == 0x12345678u, fastmem,
             "cached mode loads the RAM value");
  check_mode(bus_read32(bus, 0x00100080) == 0x12345678u, fastmem,
             "isolated stores leave RAM unchanged");
  Cpu jit_cpu = machine->cpu;

  reset_cpu_for_program(machine, pc);
  mem_zero(machine->cpu.icache_code, (iz)sizeof(machine->cpu.icache_code));
  mem_zero(machine->cpu.icache_tag, (iz)sizeof(machine->cpu.icache_tag));
  u32 steps = 0;
  while (machine->cpu.pc != stop_pc && steps++ < 100000) {
    cpu_step(&machine->cpu, bus);
  }
  check_mode(machine->cpu.pc == stop_pc, fastmem,
             "isolated-mode single-step reaches the watch pc");
  check_cpu_same(&jit_cpu, &machine->cpu,
                 "isolated-mode JIT matches single-step");
  check_mode(memcmp(jit_cpu.icache_code, machine->cpu.icache_code,
                    sizeof(jit_cpu.icache_code)) == 0,
             fastmem, "isolated-mode i-cache code matches single-step");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_isolated_mode() {
  test_jit_isolated_mode(false);
  test_jit_isolated_mode(true);
}

void test_jit_exception_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  // Signed overflow in a normal op.
  u32 ovf = 0x00100680;
  bus_write32(bus, ovf + 0, 0x3C087FFF); // lui t0, 0x7FFF
  bus_write32(bus, ovf + 4, 0x3508FFFF); // ori t0, t0, 0xFFFF
  bus_write32(bus, ovf + 8, 0x21080001); // addi t0, t0, 1
  bus_write32(bus, ovf + 12, 0);
  CachedBlock* block = code_cache_lookup(cache, bus, ovf, nullptr, 0);
  check(block != nullptr && block->count >= 3, "jit overflow block built");
  check_jit_block(machine, block, ovf, "jit overflow matches");

  // Syscall stops the block before its successor.
  u32 sys = 0x001006C0;
  bus_write32(bus, sys + 0, 0x0000000C);
  bus_write32(bus, sys + 4, 0);
  block = code_cache_lookup(cache, bus, sys, nullptr, 0);
  check(block != nullptr && block->count >= 1, "jit syscall block built");
  check_jit_block(machine, block, sys, "jit syscall matches");

  // Overflow in a taken branch's delay slot sets EPC to the branch and BT.
  u32 ds = 0x00100700;
  bus_write32(bus, ds + 0, 0x3C087FFF);  // lui t0, 0x7FFF
  bus_write32(bus, ds + 4, 0x3508FFFF);  // ori t0, t0, 0xFFFF
  bus_write32(bus, ds + 8, 0x10000002);  // beq zero, zero, +2
  bus_write32(bus, ds + 12, 0x21080001); // addi t0, t0, 1 (delay slot)
  bus_write32(bus, ds + 16, 0);
  bus_write32(bus, ds + 20, 0);
  block = code_cache_lookup(cache, bus, ds, nullptr, 0);
  check(block != nullptr && block->count == 4,
        "jit delay-slot exception block built");
  check_jit_block(machine, block, ds, "jit delay-slot exception matches");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_overflow_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "overflow differential JIT created");

  u32 const values[] = {
      0u,          1u,          2u,          0x7FFFFFFFu, 0x80000000u,
      0xFFFFFFFFu, 0x7FFFFFFEu, 0x80000001u, 0x40000000u, 0xC0000000u,
      0x0000FFFFu, 0xFFFF0000u, 0x12345678u, 0xDEADBEEFu,
  };
  u32 rng = 0x9E3779B9u;
  u32 case_index = 0;
  for (u32 kind = 0; kind < 3; kind++) {
    for (u32 sample = 0; sample < 18; sample++) {
      u32 rs = sample < countof(values) ? values[sample] : next_random32(&rng);
      u32 rt = sample < countof(values) ? values[countof(values) - 1 - sample]
                                        : next_random32(&rng);
      s16 imm = (s16)(sample < countof(values)
                          ? (s32)values[countof(values) - 1 - sample]
                          : (s32)next_random32(&rng));
      u32 pc = 0x00160000u + case_index * 0x40u;
      case_index++;
      u32 pos = pc;
      emit_test_load_imm(bus, &pos, 8, rs);
      if (kind != 2) {
        emit_test_load_imm(bus, &pos, 9, rt);
      }
      if (kind == 0) {
        bus_write32(bus, pos, encode_r(8, 9, 10, 0, 0x20)); // add
      } else if (kind == 1) {
        bus_write32(bus, pos, encode_r(8, 9, 10, 0, 0x22)); // sub
      } else {
        bus_write32(bus, pos, encode_i(0x08, 8, 10, (u32)(u16)imm)); // addi
      }
      pos += 4;
      bus_write32(bus, pos, 0); // nop
      pos += 4;
      bus_write32(bus, pos, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
      pos += 4;
      bus_write32(bus, pos, 0); // delay slot
      pos += 4;
      CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
      check(block != nullptr && (u32)block->count * 4u == pos - pc,
            "jit overflow differential block built");
      char label[64];
      std::snprintf(label, sizeof(label), "jit overflow case %u kind %u",
                    sample, kind);
      check_jit_block(machine, block, pc, label);
      check(block != nullptr, "jit overflow block stays available");
    }
  }

  // Overflow in branch delay slots preserves EPC and CAUSE.BD/BT.
  struct DelayCase {
    u32 rs;
    u32 rt;
    u32 op_inst;
  };
  DelayCase const delay_cases[] = {
      {0x7FFFFFFFu, 1u, encode_r(8, 9, 10, 0, 0x20)}, // add
      {0x80000000u, 1u, encode_r(8, 9, 10, 0, 0x22)}, // sub
      {0x7FFFFFFFu, 0u, encode_i(0x08, 8, 10, 1)},    // addi
  };
  for (u32 i = 0; i < countof(delay_cases); i++) {
    DelayCase const& item = delay_cases[i];
    u32 pc = 0x00168000u + i * 0x60u;
    u32 pos = pc;
    emit_test_load_imm(bus, &pos, 8, item.rs);
    if ((item.op_inst >> 26) == 0) {
      emit_test_load_imm(bus, &pos, 9, item.rt);
    }
    bus_write32(bus, pos, encode_i(0x04, 0, 0, 1)); // beq zero, zero, +1
    pos += 4;
    bus_write32(bus, pos, item.op_inst); // delay slot overflows
    pos += 4;
    bus_write32(bus, pos, 0x240B0055); // target marker
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "jit delay-slot overflow block built");
    char label[64];
    std::snprintf(label, sizeof(label), "jit delay-slot overflow case %u", i);
    check_jit_block(machine, block, pc, label);
  }

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_block_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00100000;
  bus_write32(bus, pc + 0, 0x24080003);  // addiu t0, zero, 3
  bus_write32(bus, pc + 4, 0x24090004);  // addiu t1, zero, 4
  bus_write32(bus, pc + 8, 0x01095021);  // addu t2, t0, t1
  bus_write32(bus, pc + 12, 0x000A5880); // sll t3, t2, 2
  write_jump(machine, pc + 16, pc);
  bus_write32(bus, pc + 20, 0); // nop

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 6, "jit differential block built");
  check_jit_block(machine, block, pc,
                  "jit block matches the block interpreter");

  u32 load_pc = 0x00100100;
  bus_write32(bus, 0x00100080, 0xDEADBEEFu);
  bus_write32(bus, load_pc + 0, 0x3C090010); // lui t1, 0x0010
  bus_write32(bus, load_pc + 4, 0x8D280080); // lw t0, 0x80(t1)
  bus_write32(bus, load_pc + 8, 0x01085021); // addu t2, t0, t0
  write_jump(machine, load_pc + 12, load_pc);
  bus_write32(bus, load_pc + 16, 0);

  CachedBlock* load_block = code_cache_lookup(cache, bus, load_pc, nullptr, 0);
  check(load_block != nullptr && load_block->count == 5,
        "jit load block built");
  check_jit_block(machine, load_block, load_pc,
                  "jit load block matches the block interpreter");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_two_way_chain_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "two-way chain JIT created");

  u32 const base = 0x00190000u;
  u32 const func = base + 0x100u;
  u32 const exit_pc = base + 0x200u;
  u32 pos = base;
  auto emit = [&](u32 word) {
    bus_write32(bus, pos, word);
    pos += 4;
  };
  emit(encode_i(0x09, 8, 8, 1));  // addiu t0, t0, 1
  emit(encode_i(0x09, 0, 9, 50)); // addiu t1, zero, 50
  u32 const call1 = pos;
  emit(encode_j(0x03, func)); // jal func
  emit(0);
  u32 const call2 = pos;
  emit(encode_j(0x03, func)); // jal func
  emit(0);
  emit(encode_r(8, 9, 10, 0, 0x2A)); // slt t2, t0, t1
  u32 const branch_pc = pos;
  u32 const loop = base;
  emit(encode_i(0x05, 10, 0,
                ((loop - (branch_pc + 4u)) >> 2) & 0xFFFFu)); // bne t2,zero
  emit(0);
  emit(encode_j(0x02, exit_pc)); // j exit
  emit(0);

  bus_write32(bus, func + 0, encode_i(0x09, 16, 16, 1));   // addiu s0, s0, 1
  bus_write32(bus, func + 4, encode_r(31, 0, 0, 0, 0x08)); // jr ra
  bus_write32(bus, func + 8, 0);
  bus_write32(bus, exit_pc + 0, encode_j(0x02, exit_pc));
  bus_write32(bus, exit_pc + 4, 0);

  u32 watch_pc = exit_pc;
  CpuWatch watch{&watch_pc, 1, nullptr};
  auto run_jit_to_watch = [&]() {
    reset_cpu_for_program(machine, base);
    CpuRunStop stop =
        cpu_run_until(&machine->cpu, bus, cache, 4'000'000, watch);
    check(stop == CpuRunStop::WatchPc, "two-way chain reaches watch");
    return (Cpu)machine->cpu;
  };
  auto run_steps_to_watch = [&]() {
    reset_cpu_for_program(machine, base);
    u32 guard = 0;
    while (machine->cpu.pc != exit_pc && guard++ < 200000) {
      cpu_step(&machine->cpu, bus);
    }
    check(machine->cpu.pc == exit_pc, "two-way reference reaches watch");
    return (Cpu)machine->cpu;
  };

  Cpu jit_cpu = run_jit_to_watch();
  CachedBlock* func_block = code_cache_lookup(cache, bus, func, nullptr, 0);
  check(func_block != nullptr, "two-way function block cached");
  u32 const ret1 = call1 + 8u;
  u32 const ret2 = call2 + 8u;
  bool const pair_matches =
      (func_block->jit_next_pc == ret1 && func_block->jit_next_pc2 == ret2) ||
      (func_block->jit_next_pc == ret2 && func_block->jit_next_pc2 == ret1);
  check(pair_matches && func_block->jit_next_block != nullptr &&
            func_block->jit_next_block2 != nullptr,
        "two-way successor cache retained both call sites");
  Cpu ref_cpu = run_steps_to_watch();
  check_cpu_same(&jit_cpu, &ref_cpu, "two-way chain matches single-step");
  check(jit_cpu.gpr[16] == 100u, "two-way chain calls both sites");

  // Patching the function changes its words and advances the code
  // generation; a stale cached successor must not execute old code.
  bus_write32(bus, func + 0, encode_i(0x09, 16, 16, 2)); // addiu s0, s0, 2
  bus->code_generation++;
  Cpu patched_jit = run_jit_to_watch();
  Cpu patched_ref = run_steps_to_watch();
  check_cpu_same(&patched_jit, &patched_ref,
                 "patched two-way target matches single-step");
  check(patched_jit.gpr[16] == 200u, "two-way chain executes patched function");

  // A mapping change clears successor links and the shared return stack.
  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  check(func_block->jit_next_pc == 0 && func_block->jit_next_pc2 == 0 &&
            func_block->jit_next_block == nullptr &&
            func_block->jit_next_block2 == nullptr && cache->jit_ras_top == 0,
        "mapping change clears successor and return caches");

  Cpu mapped_jit = run_jit_to_watch();
  Cpu mapped_ref = run_steps_to_watch();
  check_cpu_same(&mapped_jit, &mapped_ref,
                 "mapped two-way chain matches single-step");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_chain_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "chain differential JIT created");

  // Two-block loop: the first block runs the loop body, the second holds the
  // exit jump and the self-loop the run stops at.
  u32 pc = 0x00110000;
  u32 exit_pc = pc + 0x24;
  bus_write32(bus, pc + 0x00, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, pc + 0x04, 0x24090064); // addiu t1, zero, 100
  bus_write32(bus, pc + 0x08, 0x25080001); // addiu t0, t0, 1
  bus_write32(bus, pc + 0x0C, 0xAC080180); // sw t0, 0x180(zero)
  bus_write32(bus, pc + 0x10, 0x0109502A); // slt t2, t0, t1
  bus_write32(bus, pc + 0x14, 0x1540FFFC); // bne t2, zero, loop
  bus_write32(bus, pc + 0x18, 0);          // delay slot
  bus_write32(bus, pc + 0x1C,
              0x08000000u | ((exit_pc >> 2) & 0x03FFFFFFu)); // j exit
  bus_write32(bus, pc + 0x20, 0);                            // delay slot
  bus_write32(bus, exit_pc + 0, 0x08000000u | ((exit_pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, exit_pc + 4, 0);

  u32 watch_pc = exit_pc;
  CpuWatch watch{&watch_pc, 1, nullptr};
  reset_cpu_for_program(machine, pc);
  CpuRunStop stop = cpu_run_until(&machine->cpu, bus, cache, 1'000'000, watch);
  check(stop == CpuRunStop::WatchPc,
        "chain differential stops at the watch pc");
  Cpu jit_cpu = machine->cpu;
  u32 stored = bus_read32(bus, 0x00000180);

  reset_cpu_for_program(machine, pc);
  u32 guard = 0;
  while (machine->cpu.pc != exit_pc && guard++ < 200000) {
    cpu_step(&machine->cpu, bus);
  }
  check(machine->cpu.pc == exit_pc, "chained reference reaches the exit pc");
  check_cpu_same(&jit_cpu, &machine->cpu, "chained blocks match single-step");
  check(stored == 100u, "chained loop runs every iteration");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_scratchpad_fastmem() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  if (bus->fastmem_base != nullptr) {
    cache->jit = jit_create(machine->persistent);
    check(cache->jit != nullptr, "scratchpad fastmem JIT created");

    u32 const pc = 0x00130000;
    bus_write32(bus, pc + 0, encode_i(0x0F, 0, 8, 0x1F80));   // lui t0
    bus_write32(bus, pc + 4, encode_i(0x0F, 0, 9, 0x1122));   // lui t1
    bus_write32(bus, pc + 8, encode_i(0x0D, 9, 9, 0x3344));   // ori t1
    bus_write32(bus, pc + 12, encode_i(0x2B, 8, 9, 0x10));    // sw t1,16(t0)
    bus_write32(bus, pc + 16, encode_i(0x23, 8, 10, 0x10));   // lw t2,16(t0)
    bus_write32(bus, pc + 20, encode_i(0x24, 8, 11, 0x10));   // lbu t3
    bus_write32(bus, pc + 24, encode_i(0x21, 8, 12, 0x12));   // lh t4
    bus_write32(bus, pc + 28, encode_i(0x25, 8, 13, 0x12));   // lhu t5
    bus_write32(bus, pc + 32, encode_i(0x0F, 0, 14, 0x9F80)); // lui t6
    bus_write32(bus, pc + 36, encode_i(0x23, 14, 15, 0x10));  // lw t7 KSEG0
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "scratchpad block built");
    u64 const patches_before = jit_patch_count(cache->jit);
    check_jit_block(machine, block, pc, "scratchpad fast path matches");
    check(jit_patch_count(cache->jit) > patches_before,
          "scratchpad first access patches to the direct stub");
    check(machine->cpu.gpr[10] == 0x11223344u, "scratchpad word load");
    check(machine->cpu.gpr[11] == 0x44u, "scratchpad unsigned byte load");
    check(machine->cpu.gpr[12] == 0x1122u, "scratchpad halfword load");
    check(machine->cpu.gpr[13] == 0x1122u, "scratchpad unsigned halfword load");
    check(machine->cpu.gpr[15] == 0x11223344u, "KSEG0 scratchpad alias load");
    check(bus_read32(bus, 0x1F800010u) == 0x11223344u,
          "scratchpad store reached checked path");
    check(bus_read32(bus, 0x9F800010u) == 0x11223344u,
          "scratchpad KSEG0 alias sees same bytes");

    // Store through the KSEG0 alias and observe through KUSEG.
    u32 const pc2 = 0x00130100;
    bus_write32(bus, pc2 + 0, encode_i(0x0F, 0, 8, 0x9F80));   // lui t0
    bus_write32(bus, pc2 + 4, encode_i(0x09, 0, 9, 0x55));     // addiu t1
    bus_write32(bus, pc2 + 8, encode_i(0x28, 8, 9, 0x20));     // sb t1,32(t0)
    bus_write32(bus, pc2 + 12, encode_i(0x0F, 0, 10, 0x1F80)); // lui t2
    bus_write32(bus, pc2 + 16, encode_i(0x24, 10, 11, 0x20));  // lbu t3
    block = code_cache_lookup(cache, bus, pc2, nullptr, 0);
    check(block != nullptr, "KSEG0 scratchpad block built");
    check_jit_block(machine, block, pc2, "KSEG0 scratchpad write matches");
    check((bus_read32(bus, 0x1F800020u) & 0xFFu) == 0x55u,
          "KSEG0 scratchpad store visible through KUSEG");

    // The invalid tail and KSEG1 aliases remain bus faults.
    u32 const tail_pc = 0x00130200;
    bus_write32(bus, tail_pc + 0, encode_i(0x0F, 0, 8, 0x1F80));
    bus_write32(bus, tail_pc + 4, encode_i(0x0D, 8, 8, 0x400));
    bus_write32(bus, tail_pc + 8, encode_i(0x23, 8, 9, 0));
    block = code_cache_lookup(cache, bus, tail_pc, nullptr, 0);
    check(block != nullptr, "scratchpad tail block built");
    check_jit_block(machine, block, tail_pc, "scratchpad tail faults");
    check((machine->cpu.cop0[COP0_CAUSE] & 0x7Cu) == (EXC_DBE << 2),
          "scratchpad tail raises DBE");

    u32 const kseg1_pc = 0x00130240;
    bus_write32(bus, kseg1_pc + 0, encode_i(0x0F, 0, 8, 0xBF80));
    bus_write32(bus, kseg1_pc + 4, encode_i(0x23, 8, 9, 0));
    block = code_cache_lookup(cache, bus, kseg1_pc, nullptr, 0);
    check(block != nullptr, "scratchpad KSEG1 block built");
    check_jit_block(machine, block, kseg1_pc, "scratchpad KSEG1 faults");
    check((machine->cpu.cop0[COP0_CAUSE] & 0x7Cu) == (EXC_DBE << 2),
          "scratchpad KSEG1 raises DBE");
  }

  // Fastmem off still serves scratchpad through the checked path.
  Arena* checked_arena = arena_create(64 << 20);
  Machine* checked = machine_create(checked_arena, MachineConfig{
                                                       .fastmem = false,
                                                   });
  Bus* cbus = &checked->bus;
  CodeCache* ccache = &checked->cache;
  check(cbus->fastmem_base == nullptr, "checked scratchpad has no window");
  ccache->jit = jit_create(checked->persistent);
  check(ccache->jit != nullptr, "checked scratchpad JIT created");
  u32 const cpc = 0x00130300;
  bus_write32(cbus, cpc + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(cbus, cpc + 4, encode_i(0x09, 0, 9, 0x55));
  bus_write32(cbus, cpc + 8, encode_i(0x28, 8, 9, 0x30));
  bus_write32(cbus, cpc + 12, encode_i(0x24, 8, 10, 0x30));
  CachedBlock* cblock = code_cache_lookup(ccache, cbus, cpc, nullptr, 0);
  check(cblock != nullptr, "checked scratchpad block built");
  check_jit_block(checked, cblock, cpc, "checked scratchpad fallback matches");
  check(cbus->scratch[0x30] == 0x55, "checked scratchpad write");
  machine_destroy(checked);
  arena_destroy(checked_arena);
  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_slow_access_continuation() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "slow-access continuation JIT created");
  bus_write16(bus, 0x1F801074u, 0x0234u); // I_MASK readable slow register
  bus->immediate = false;

  // Slow MMIO load with a dependent successor (load-delay mode).
  u32 const pc_delay = 0x00131000;
  bus_write32(bus, pc_delay + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(bus, pc_delay + 4, encode_i(0x0D, 8, 8, 0x1074));
  bus_write32(bus, pc_delay + 8, encode_i(0x23, 8, 9, 0));
  bus_write32(bus, pc_delay + 12, encode_r(9, 9, 10, 0, 0x21)); // addu t2,t1,t1
  bus_write32(bus, pc_delay + 16, encode_i(0x09, 0, 11, 5));
  CachedBlock* block = code_cache_lookup(cache, bus, pc_delay, nullptr, 0);
  check(block != nullptr, "slow MMIO delayed load block built");
  check_jit_block(machine, block, pc_delay, "slow MMIO delayed load continues");
  check(machine->cpu.gpr[9] == 0x234u && machine->cpu.gpr[10] == 0u &&
            machine->cpu.gpr[11] == 5u,
        "slow MMIO delayed load commits after the delay slot");

  // Slow MMIO load whose successor does not read the result (immediate mode),
  // followed by a later dependent use.
  u32 const pc_imm = 0x00131040;
  bus_write32(bus, pc_imm + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(bus, pc_imm + 4, encode_i(0x0D, 8, 8, 0x1074));
  bus_write32(bus, pc_imm + 8, encode_i(0x23, 8, 9, 0));
  bus_write32(bus, pc_imm + 12, encode_i(0x09, 0, 11, 7));
  bus_write32(bus, pc_imm + 16, encode_r(9, 9, 10, 0, 0x21));
  block = code_cache_lookup(cache, bus, pc_imm, nullptr, 0);
  check(block != nullptr, "slow MMIO immediate load block built");
  check_jit_block(machine, block, pc_imm, "slow MMIO immediate load continues");
  check(machine->cpu.gpr[9] == 0x234u && machine->cpu.gpr[10] == 0x468u &&
            machine->cpu.gpr[11] == 7u,
        "slow MMIO immediate load cached and reused");

  // A non-immediate GPU store continues into the following instruction.
  u32 const pc_gpu = 0x00131080;
  bus_write32(bus, pc_gpu + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(bus, pc_gpu + 4, encode_i(0x0D, 8, 8, 0x1810));
  bus_write32(bus, pc_gpu + 8, encode_i(0x0F, 0, 9, 0x0400));
  bus_write32(bus, pc_gpu + 12, encode_i(0x0D, 9, 9, 0x0003));
  bus_write32(bus, pc_gpu + 16, encode_i(0x2B, 8, 9, 4)); // sw to GP1
  bus_write32(bus, pc_gpu + 20, encode_i(0x09, 0, 10, 0x77));
  block = code_cache_lookup(cache, bus, pc_gpu, nullptr, 0);
  check(block != nullptr, "GPU store continuation block built");
  check_jit_block(machine, block, pc_gpu, "GPU GP1 write continues block");
  check(machine->gpu.dma_direction == 3 && machine->cpu.gpr[10] == 0x77 &&
            !bus->immediate,
        "GPU GP1 write updated state without immediate boundary");

  // A GPU GP0(1Fh) write raises IRQ1 and keeps the scheduler boundary.
  u32 const pc_irq = 0x001310C0;
  bus_write32(bus, pc_irq + 0, encode_i(0x0F, 0, 8, 0x1F80));
  bus_write32(bus, pc_irq + 4, encode_i(0x0D, 8, 8, 0x1810));
  bus_write32(bus, pc_irq + 8, encode_i(0x0F, 0, 9, 0x1F00));
  bus_write32(bus, pc_irq + 12, encode_i(0x2B, 8, 9, 0)); // GP0 1Fh
  bus_write32(bus, pc_irq + 16, encode_i(0x09, 0, 10, 0x77));
  block = code_cache_lookup(cache, bus, pc_irq, nullptr, 0);
  check(block != nullptr, "GPU irq boundary block built");
  check_jit_block(machine, block, pc_irq,
                  "GPU GP0(1F) write stops at boundary");
  check((machine->interrupts.status & (1u << INTERRUPTS_IRQ_GPU)) != 0 &&
            machine->cpu.gpr[10] == 0,
        "GPU GP0(1F) latches IRQ1 and exits before next op");

  // A slow BIOS store completes and continues to the following instruction.
  u32 const pc_bios_store = 0x00131100;
  bus_write32(bus, pc_bios_store + 0, encode_i(0x0F, 0, 8, 0x1FC0));
  bus_write32(bus, pc_bios_store + 4, encode_i(0x09, 0, 9, 0x1111));
  bus_write32(bus, pc_bios_store + 8, encode_i(0x2B, 8, 9, 0));
  bus_write32(bus, pc_bios_store + 12, encode_i(0x09, 0, 10, 0x77));
  block = code_cache_lookup(cache, bus, pc_bios_store, nullptr, 0);
  check(block != nullptr, "BIOS store continuation block built");
  check_jit_block(machine, block, pc_bios_store,
                  "BIOS store continuation matches");
  check(machine->cpu.gpr[10] == 0x77, "BIOS store continues block");

  // A branch delay slot performing a slow load must leave pc at the target
  // and still match the block interpreter's exit state.
  u32 const pc_slot = 0x00131140;
  bus_write32(bus, pc_slot + 0, encode_i(0x0F, 0, 25, 0x1F80));  // lui t9
  bus_write32(bus, pc_slot + 4, encode_i(0x0D, 25, 25, 0x1074)); // ori t9
  bus_write32(bus, pc_slot + 8, encode_i(0x09, 0, 24, 1));       // addiu t8
  bus_write32(bus, pc_slot + 12, encode_i(0x05, 24, 0, 2));      // bne t8,0,+2
  bus_write32(bus, pc_slot + 16, encode_i(0x23, 25, 9, 0));      // lw t1 delay
  bus_write32(bus, pc_slot + 20, encode_i(0x09, 0, 10, 99));
  bus_write32(bus, pc_slot + 24, encode_i(0x09, 0, 11, 7));
  block = code_cache_lookup(cache, bus, pc_slot, nullptr, 0);
  check(block != nullptr, "slow delay-slot block built");
  check_jit_block(machine, block, pc_slot,
                  "slow delay-slot load matches interpreter");
  check(machine->cpu.pending_load.valid && machine->cpu.pending_load.reg == 9 &&
            machine->cpu.pending_load.value == 0x234u &&
            machine->cpu.pc == pc_slot + 24,
        "slow delay-slot load leaves pending value and branch target");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_many_slow_pcs() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  if (bus->fastmem_base == nullptr) {
    machine_destroy(machine);
    arena_destroy(arena);
    return;
  }
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "many-slow-pc JIT created");
  bus_write16(bus, 0x1F801074u, 0x0234u);
  bus->immediate = false;

  u32 last_pc = 0;
  for (u32 i = 0; i < 70; i++) {
    u32 pc = 0x00140000u + i * 0x40u;
    bus_write32(bus, pc + 0, encode_i(0x0F, 0, 8, 0x1F80));
    bus_write32(bus, pc + 4, encode_i(0x0D, 8, 8, 0x1074));
    bus_write32(bus, pc + 8, encode_i(0x23, 8, 9, 0));
    bus_write32(bus, pc + 12, 0);
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, "many-slow-pc block built");
    void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(entry != nullptr, "many-slow-pc block compiled");
    u32 cycles = 0;
    run_jit_entry_once(machine, entry, pc, &cycles);
    check(machine->cpu.gpr[9] == 0x234u, "many-slow-pc load value");
    last_pc = pc;
  }
  u64 const patches = jit_patch_count(cache->jit);
  check(patches >= 70, "many slow PCs patched distinct callsites");
  // Recompiling after a code-generation change keeps using the slow set
  // without refaulting.
  bus->code_generation++;
  CachedBlock* rebuilt = code_cache_lookup(cache, bus, last_pc, nullptr, 0);
  check(rebuilt != nullptr, "rebuilt slow-PC block available");
  void* entry = cache->jit->compile(cache->jit->ctx, bus, rebuilt);
  check(entry != nullptr, "rebuilt slow-PC block compiled");
  u32 cycles = 0;
  run_jit_entry_once(machine, entry, last_pc, &cycles);
  check(jit_patch_count(cache->jit) == patches,
        "slow-PC set prevents refault after rebuild");
  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_helper_chain_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "helper chain JIT created");

  // The loop body contains two non-inlined helpers (multu and mflo), so every
  // iteration crosses the cycle sync and then chains back through the block
  // end. The exit jump is a separate block.
  u32 pc = 0x00120000;
  u32 exit_pc = pc + 0x2C;
  bus_write32(bus, pc + 0x00, 0x24080000); // addiu t0, zero, 0
  bus_write32(bus, pc + 0x04, 0x24090064); // addiu t1, zero, 100
  bus_write32(bus, pc + 0x08, 0x25080001); // addiu t0, t0, 1
  bus_write32(bus, pc + 0x0C, 0x01090019); // multu t0, t1
  bus_write32(bus, pc + 0x10, 0x00005012); // mflo t2
  bus_write32(bus, pc + 0x14, 0xAC0A0180); // sw t2, 0x180(zero)
  bus_write32(bus, pc + 0x18, 0x0109582A); // slt t3, t0, t1
  bus_write32(bus, pc + 0x1C, 0x1560FFFA); // bne t3, zero, loop
  bus_write32(bus, pc + 0x20, 0);          // delay slot
  bus_write32(bus, pc + 0x24,
              0x08000000u | ((exit_pc >> 2) & 0x03FFFFFFu)); // j exit
  bus_write32(bus, pc + 0x28, 0);                            // delay slot
  bus_write32(bus, exit_pc + 0, 0x08000000u | ((exit_pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, exit_pc + 4, 0);

  u32 watch_pc = exit_pc;
  CpuWatch watch{&watch_pc, 1, nullptr};
  reset_cpu_for_program(machine, pc);
  CpuRunStop stop = cpu_run_until(&machine->cpu, bus, cache, 1'000'000, watch);
  check(stop == CpuRunStop::WatchPc, "helper chain stops at the watch pc");
  Cpu jit_cpu = machine->cpu;
  u32 stored = bus_read32(bus, 0x00000180);

  reset_cpu_for_program(machine, pc);
  u32 guard = 0;
  while (machine->cpu.pc != exit_pc && guard++ < 200000) {
    cpu_step(&machine->cpu, bus);
  }
  check(machine->cpu.pc == exit_pc,
        "helper chain reference reaches the exit pc");
  check_cpu_same(&jit_cpu, &machine->cpu,
                 "helper chained blocks match single-step");
  check(stored == 10000u, "helper chained loop runs every iteration");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_cop0_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "COp0 differential JIT created");

  auto run_case = [&](u32 pc, u32 sr, u32 cause, char const* label) {
    CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
    check(block != nullptr, label);
    void* entry = cache->jit->compile(cache->jit->ctx, bus, block);
    check(entry != nullptr, label);
    auto prepare = [&]() {
      reset_cpu_for_program(machine, pc);
      machine->cpu.cop0[COP0_SR] = sr;
      machine->cpu.cop0[COP0_CAUSE] = cause;
      machine->cpu.irq_pending = 0;
    };
    prepare();
    cache->jit->bind(cache->jit->ctx, bus);
    u32 const jit_cycles = ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))entry)(
        &machine->cpu, bus, cache, 0);
    cache->jit->unbind(cache->jit->ctx);
    Cpu const jit_cpu = machine->cpu;
    prepare();
    u32 const block_cycles = cpu_run_block(&machine->cpu, bus, block);
    check_cpu_same(&jit_cpu, &machine->cpu, label);
    check(jit_cycles == block_cycles, label);
  };

  u32 const cause_pc = 0x00180000;
  bus_write32(bus, cause_pc + 0, 0x3C08FFFF);  // lui t0, 0xFFFF
  bus_write32(bus, cause_pc + 4, 0x3508FFFF);  // ori t0, t0, 0xFFFF
  bus_write32(bus, cause_pc + 8, 0x40886800);  // mtc0 t0, CAUSE
  bus_write32(bus, cause_pc + 12, 0x40096800); // mfc0 t1, CAUSE
  bus_write32(bus, cause_pc + 16,
              0x08000000u | ((cause_pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, cause_pc + 20, 0);
  run_case(cause_pc, SR_IEC | CAUSE_IP0 | CAUSE_IP2, 0u,
           "COp0 cause writable bits match");
  check(machine->cpu.gpr[9] == (CAUSE_IP0 | CAUSE_IP1),
        "COp0 CAUSE write masks pending lines");
  check(machine->cpu.irq_pending == CAUSE_IP0,
        "COp0 CAUSE write refreshes irq_pending");

  u32 const prid_pc = 0x00180080;
  bus_write32(bus, prid_pc + 0, 0x400A7800); // mfc0 t2, PRID
  bus_write32(bus, prid_pc + 4, 0x08000000u | ((prid_pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, prid_pc + 8, 0);
  run_case(prid_pc, 0, 0, "COp0 PRID constant matches");
  check(machine->cpu.gpr[10] == CPU_PRID_VALUE, "COp0 PRID constant value");

  u32 const sr_pc = 0x00180100;
  bus_write32(bus, sr_pc + 0, 0x24080101); // addiu t0, zero, 0x101
  bus_write32(bus, sr_pc + 4, 0x40886000); // mtc0 t0, SR
  run_case(sr_pc, 0, CAUSE_IP0 | CAUSE_IP2, "COp0 SR write matches");
  check(machine->cpu.cop0[COP0_SR] == 0x101u, "COp0 SR write value");
  check(machine->cpu.irq_pending == CAUSE_IP0,
        "COp0 SR write refreshes irq_pending");

  u32 const rfe_pc = 0x00180140;
  bus_write32(bus, rfe_pc, 0x42000010); // rfe
  run_case(rfe_pc, 0x105, CAUSE_IP0, "COp0 RFE matches");
  check(machine->cpu.cop0[COP0_SR] == 0x101u, "COp0 RFE shifts SR bits");
  check(machine->cpu.irq_pending == CAUSE_IP0,
        "COp0 RFE refreshes irq_pending");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_mixed_codegen_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00150000;
  bus_write32(bus, pc + 0, 0x24080100);  // addiu t0, zero, 0x100
  bus_write32(bus, pc + 4, 0x24090023);  // addiu t1, zero, 0x23
  bus_write32(bus, pc + 8, 0x01095020);  // add t2, t0, t1
  bus_write32(bus, pc + 12, 0x01495822); // sub t3, t2, t1
  bus_write32(bus, pc + 16, 0x216C0007); // addi t4, t3, 7
  bus_write32(bus, pc + 20, 0x408C4000); // mtc0 t4, BADVADDR
  bus_write32(bus, pc + 24, 0x400D4000); // mfc0 t5, BADVADDR
  bus_write32(bus, pc + 28, 0x40127800); // mfc0 s2, PRID
  bus_write32(bus, pc + 32, 0x01090018); // mult t0, t1
  bus_write32(bus, pc + 36, 0x00007812); // mflo t7
  bus_write32(bus, pc + 40, 0x0109001B); // divu t0, t1
  bus_write32(bus, pc + 44, 0x00008010); // mfhi s0
  bus_write32(bus, pc + 48, 0x08000000u | ((pc >> 2) & 0x03FFFFFFu));
  bus_write32(bus, pc + 52, 0);
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count == 14,
        "mixed codegen differential block built");
  check_jit_block(machine, block, pc, "mixed codegen JIT matches interpreter");
  check(machine->cpu.gpr[18] == CPU_PRID_VALUE,
        "mixed codegen PRID constant matches");

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_jit_muldiv_differential() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "muldiv JIT created");

  u32 pc = 0x00140000;
  bus_write32(bus, pc + 0x00, 0x24080064); // addiu t0, zero, 100
  bus_write32(bus, pc + 0x04, 0x24090064); // addiu t1, zero, 100
  bus_write32(bus, pc + 0x08, 0x01090019); // multu t0, t1
  bus_write32(bus, pc + 0x0C, 0x00005012); // mflo t2
  bus_write32(bus, pc + 0x10, 0xAC0A0180); // sw t2, 0x180(zero)

  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && block->count >= 5, "muldiv block built");
  check_jit_block(machine, block, pc, "jit muldiv block matches");
  check(machine->cpu.lo == 10000u, "jit muldiv lo value");

  // Thresholds, signed magnitudes, divide-by-zero, and INT_MIN/-1 must match
  // both the interpreter and the documented helper behavior.
  u32 case_index = 0;
  auto run_case = [&](u32 kind, u32 rs, u32 rt) {
    u32 case_pc = 0x00170000u + case_index * 0x40u;
    u32 const label_index = case_index++;
    u32 pos = case_pc;
    emit_test_load_imm(bus, &pos, 8, rs);
    emit_test_load_imm(bus, &pos, 9, rt);
    u32 inst = 0;
    switch (kind) {
    case 0:
      inst = encode_r(8, 9, 0, 0, 0x18); // mult
      break;
    case 1:
      inst = encode_r(8, 9, 0, 0, 0x19); // multu
      break;
    case 2:
      inst = encode_r(8, 9, 0, 0, 0x1A); // div
      break;
    case 3:
      inst = encode_r(8, 9, 0, 0, 0x1B); // divu
      break;
    default:
      NOTREACHED();
      break;
    }
    bus_write32(bus, pos, inst);
    pos += 4;
    bus_write32(bus, pos, 0x08000000u | ((case_pc >> 2) & 0x03FFFFFFu));
    pos += 4;
    bus_write32(bus, pos, 0);
    CachedBlock* case_block =
        code_cache_lookup(cache, bus, case_pc, nullptr, 0);
    check(case_block != nullptr, "muldiv matrix block built");
    char label[64];
    std::snprintf(label, sizeof(label), "muldiv matrix %u", label_index);
    check_jit_block(machine, case_block, case_pc, label);
    // The block tail's jump and delay-slot nop each add one fetch cycle after
    // the multiply/divide's ready time is stamped.
    u64 const ready_base = machine->cpu.cycles_total - 2u;
    u32 expected_lo = 0;
    u32 expected_hi = 0;
    if (kind == 0) {
      s64 const value = (s64)(s32)rs * (s64)(s32)rt;
      expected_lo = (u32)(u64)value;
      expected_hi = (u32)((u64)value >> 32);
      u32 const magnitude = (s32)rs < 0 ? (u32)(-(s64)(s32)rs) : rs;
      u32 const latency = magnitude <= 0x7FFu     ? 6u
                          : magnitude <= 0xFFFFFu ? 9u
                                                  : 13u;
      check(machine->cpu.muldiv_ready == ready_base + latency,
            "mult latency boundary");
    } else if (kind == 1) {
      u64 const value = (u64)rs * (u64)rt;
      expected_lo = (u32)value;
      expected_hi = (u32)(value >> 32);
      u32 const latency = rs <= 0x7FFu ? 6u : rs <= 0xFFFFFu ? 9u : 13u;
      check(machine->cpu.muldiv_ready == ready_base + latency,
            "multu latency boundary");
    } else if (kind == 2) {
      s32 const numerator = (s32)rs;
      s32 const denominator = (s32)rt;
      if (denominator == 0) {
        expected_lo = numerator < 0 ? 1u : 0xFFFFFFFFu;
        expected_hi = (u32)numerator;
      } else if (numerator == (s32)0x80000000 && denominator == -1) {
        expected_lo = 0x80000000u;
        expected_hi = 0;
      } else {
        expected_lo = (u32)(numerator / denominator);
        expected_hi = (u32)(numerator % denominator);
      }
      check(machine->cpu.muldiv_ready == ready_base + 36u,
            "div latency boundary");
    } else {
      if (rt == 0) {
        expected_lo = 0xFFFFFFFFu;
        expected_hi = rs;
      } else {
        expected_lo = rs / rt;
        expected_hi = rs % rt;
      }
      check(machine->cpu.muldiv_ready == ready_base + 36u,
            "divu latency boundary");
    }
    check(machine->cpu.lo == expected_lo && machine->cpu.hi == expected_hi,
          "muldiv result matches reference");
  };

  u32 const mult_mags[] = {
      0u,          1u,          2u,          0x7FFu,
      0x800u,      0xFFFFFu,    0x100000u,   0x7FFFFFFFu,
      0x80000000u, 0xFFFFFFFFu, 0xFFFFF001u, 0x00000400u,
  };
  for (u32 i = 0; i < countof(mult_mags); i++) {
    u32 const rs = mult_mags[i];
    u32 const rt = (i & 1u) == 0 ? 0x12345u : 0xFFFF0001u;
    run_case(0, rs, rt);
    run_case(1, rs, rt);
  }
  struct Pair {
    u32 rs;
    u32 rt;
  };
  Pair const div_pairs[] = {
      {0u, 0u},
      {5u, 0u},
      {0xFFFFFFFBu, 0u},
      {0u, 1u},
      {7u, 3u},
      {0xFFFFFFF9u, 3u},
      {7u, 0xFFFFFFFDu},
      {0xFFFFFFF9u, 0xFFFFFFFDu},
      {0x80000000u, 0xFFFFFFFFu},
      {0x80000000u, 1u},
      {0x7FFFFFFFu, 0xFFFFFFFFu},
      {0x80000001u, 0xFFFFFFFFu},
      {0xFFFFFFFFu, 2u},
      {1u, 0xFFFFFFFEu},
  };
  for (u32 i = 0; i < countof(div_pairs); i++) {
    run_case(2, div_pairs[i].rs, div_pairs[i].rt);
    run_case(3, div_pairs[i].rs, div_pairs[i].rt);
  }
  for (u32 i = 0; i < 16; i++) {
    u32 const rs = 0x9E3779B9u * (i + 1u);
    u32 const rt = (i & 3u) == 0 ? 0u : 0x85EBCA6Bu * (i + 3u);
    run_case(0, rs, rt);
    run_case(1, rs, rt);
    run_case(2, rs, rt);
    run_case(3, rs, rt);
  }

  machine_destroy(machine);
  arena_destroy(arena);
}

void test_bios_block_differential() {
  Arena* arena = arena_create(64 << 20);
  MachineConfig config{
      .fastmem = false,
  };
  Machine* machine = machine_create(arena, config);
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "BIOS block JIT created");

  u32 const kseg1 = 0xBFC00000u;
  u32 const kseg0 = 0x9FC00000u;
  u32 const words[] = {
      0x24080003,                                 // addiu t0, zero, 3
      0x24090004,                                 // addiu t1, zero, 4
      0x01095021,                                 // addu t2, t0, t1
      0x08000000u | ((kseg1 >> 2) & 0x03FFFFFFu), // j kseg1
      0x00000000,                                 // delay slot
  };
  mem_copy(bus->bios, words, (iz)sizeof(words));

  check(!bus_fetch_is_ram(bus, kseg1), "KSEG1 BIOS is not RAM");
  check(bus_fetch_is_bios(bus, kseg1), "KSEG1 BIOS is classified as BIOS");
  check(bus_fetch_is_cacheable(bus, kseg1), "KSEG1 BIOS is cacheable");
  check(bus_fetch_is_cacheable(bus, kseg0), "KSEG0 BIOS is cacheable");
  check(bus_fetch_is_cacheable(bus, 0x00000000u), "low RAM is cacheable");
  check(bus_fetch_is_low_ram(bus, 0x00000000u), "low RAM is classified");
  check(!bus_fetch_is_low_ram(bus, 0x00010000u),
        "RAM above 64 KiB is not low RAM");
  check(!bus_fetch_is_cacheable(bus, BUS_SCRATCH_BASE),
        "scratchpad is not cacheable");
  check(!bus_fetch_is_cacheable(bus, 0x1F801810u), "I/O is not cacheable");

  CachedBlock* block = code_cache_lookup(cache, bus, kseg1, nullptr, 0);
  check(block != nullptr && block->count == 5, "KSEG1 BIOS block built");
  check(block->ops[0].fetch_cycles == 27, "KSEG1 BIOS fetch cost is 27");
  check_jit_block(machine, block, kseg1, "KSEG1 BIOS block matches");

  CachedBlock* alias = code_cache_lookup(cache, bus, kseg0, nullptr, 0);
  check(alias != nullptr && alias->pc == kseg0,
        "KSEG0 BIOS alias has its own block");
  check(alias->ops[0].fetch_cycles == 1, "KSEG0 BIOS fetch is cached");
  check_jit_block(machine, alias, kseg0, "KSEG0 BIOS block matches");

  machine_destroy(machine);
  arena_destroy(arena);
}
#endif

void test_low_ram_block_invalidation() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;

  u32 pc = 0x00002000;
  bus_write32(bus, pc + 0, 0x24080001); // addiu t0, zero, 1
  bus_write32(bus, pc + 4, 0x24090002); // addiu t1, zero, 2
  for (u32 i = 2; i < 6; i++) {
    bus_write32(bus, pc + i * 4, 0);
  }
  CachedBlock* block = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(block != nullptr && (block->flags & BLOCK_FLAG_LOW_RAM) != 0,
        "low RAM block cached");
  check(block->count >= 2, "low RAM block holds the code");

  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, block);
  check(machine->cpu.gpr[8] == 1u && machine->cpu.gpr[9] == 2u,
        "low RAM block executes");

  // The kernel patches handlers in low RAM without a cache flush: a store to
  // the cached words must invalidate them on the next lookup.
  bus_write32(bus, pc, 0x24080005); // addiu t0, zero, 5
  CachedBlock* patched = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(patched != nullptr && (BlockOp)patched->ops[0].id == BlockOp::Addiu &&
            patched->ops[0].aux == 5,
        "low RAM store invalidates cached block");
  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, patched);
  check(machine->cpu.gpr[8] == 5u, "patched low RAM block executes new word");

  // The same physical words are reached through the 2 MiB RAM mirror alias.
  bus_write32(bus, 0x80202004u, 0x24090007); // addiu t1, zero, 7
  CachedBlock* mirrored = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(mirrored != nullptr && (BlockOp)mirrored->ops[1].id == BlockOp::Addiu &&
            mirrored->ops[1].aux == 7,
        "low RAM mirror store invalidates cached block");
  reset_cpu_for_program(machine, pc);
  cpu_run_block(&machine->cpu, bus, mirrored);
  check(machine->cpu.gpr[8] == 5u && machine->cpu.gpr[9] == 7u,
        "mirror-patched low RAM block executes");

  // A write to unrelated RAM leaves the block reusable.
  bus_write32(bus, 0x00004000u, 0x12345678u);
  CachedBlock* reused = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(reused == mirrored && reused->ops[1].aux == 7,
        "unrelated RAM write keeps low RAM block cached");

#if SLOP_ENABLE_JIT
  check_jit_block(machine, mirrored, pc, "low RAM block JIT matches");
  bus_write32(bus, pc, 0x24080009); // addiu t0, zero, 9
  CachedBlock* patched_jit = code_cache_lookup(cache, bus, pc, nullptr, 0);
  check(patched_jit != nullptr && patched_jit->jit_entry == nullptr,
        "low RAM patch retires compiled block");
  check_jit_block(machine, patched_jit, pc, "patched low RAM JIT matches");
  check(machine->cpu.gpr[8] == 9u, "patched low RAM JIT executes new word");
#endif

  machine_destroy(machine);
  arena_destroy(arena);
}

#if SLOP_ENABLE_JIT && SLOP_ENABLE_FASTMEM
void test_jit_low_ram_tracking() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "low-RAM tracking JIT created");
  check(bus->window != nullptr && bus->fastmem_base != nullptr,
        "low-RAM tracking requires the guest window");

  u32 const main_pc = 0x00190000u;
  u32 const helper_pc = 0x00002000u;
  u32 const exit_pc = main_pc + 0x80u;
  u32 pos = main_pc;
  auto emit = [&](u32 word) {
    bus_write32(bus, pos, word);
    pos += 4;
  };
  u32 const loop = pos;
  emit(encode_i(0x09, 8, 8, 1));   // addiu t0, t0, 1
  emit(encode_i(0x09, 0, 9, 20));  // addiu t1, zero, 20
  emit(encode_j(0x03, helper_pc)); // jal helper
  emit(0);
  emit(encode_r(8, 9, 10, 0, 0x2A)); // slt t2, t0, t1
  u32 const branch_pc = pos;
  emit(encode_i(0x05, 10, 0,
                ((loop - (branch_pc + 4u)) >> 2) & 0xFFFFu)); // bne
  emit(0);
  emit(encode_j(0x02, exit_pc));
  emit(0);
  bus_write32(bus, helper_pc + 0, encode_i(0x09, 16, 16, 1));   // addiu s0,s0,1
  bus_write32(bus, helper_pc + 4, encode_r(31, 0, 0, 0, 0x08)); // jr ra
  bus_write32(bus, helper_pc + 8, 0);
  bus_write32(bus, exit_pc + 0, encode_j(0x02, exit_pc));
  bus_write32(bus, exit_pc + 4, 0);
  check(bus_fetch_is_low_ram(bus, helper_pc), "helper is low RAM");

  u32 watch_pc = exit_pc;
  CpuWatch watch{&watch_pc, 1, nullptr};
  auto run_jit = [&]() {
    reset_cpu_for_program(machine, main_pc);
    CpuRunStop stop =
        cpu_run_until(&machine->cpu, bus, cache, 5'000'000, watch);
    check(stop == CpuRunStop::WatchPc, "low-RAM run reaches watch");
    return (Cpu)machine->cpu;
  };
  auto run_steps = [&]() {
    reset_cpu_for_program(machine, main_pc);
    u32 guard = 0;
    while (machine->cpu.pc != exit_pc && guard++ < 200000) {
      cpu_step(&machine->cpu, bus);
    }
    check(machine->cpu.pc == exit_pc, "low-RAM reference reaches watch");
    return (Cpu)machine->cpu;
  };

  Cpu jit_cpu = run_jit();
  check(bus->low_ram_protected && !bus->low_ram_dirty,
        "stable low RAM becomes protected");
  CachedBlock* helper = code_cache_lookup(cache, bus, helper_pc, nullptr, 0);
  check(helper != nullptr && (helper->flags & BLOCK_FLAG_LOW_RAM) != 0,
        "low-RAM helper cached");
  check(helper->jit_entry != nullptr && helper->jit_chain_entry != nullptr,
        "protected low-RAM helper is chainable");
  Cpu ref_cpu = run_steps();
  check_cpu_same(&jit_cpu, &ref_cpu, "stable low-RAM chain matches steps");
  check(jit_cpu.gpr[16] == 20u, "stable low-RAM helper ran");

  // A direct low-RAM patch faults through the protected view, drops the
  // chain entry, and retains word-comparison validation while dirty.
  u32 const generation = bus->low_ram_generation;
  bus_write32(bus, helper_pc + 0, encode_i(0x09, 16, 16, 5)); // addiu s0,s0,5
  check(!bus->low_ram_protected && bus->low_ram_dirty &&
            bus->low_ram_generation == generation + 1,
        "low-RAM patch drops protection and marks dirty");
  check(helper->jit_chain_entry == nullptr, "low-RAM patch clears chain entry");
  Cpu patched_jit = run_jit();
  Cpu patched_ref = run_steps();
  check_cpu_same(&patched_jit, &patched_ref,
                 "dirty low-RAM helper matches steps");
  check(patched_jit.gpr[16] == 100u, "dirty low-RAM lookup sees patched word");

  // A mapping change is a re-protection point: invalidated code compiles
  // again with protected low-RAM views.
  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  cpu_run_until(&machine->cpu, bus, cache, machine->cpu.cycles_total, {});
  CachedBlock* reprotected =
      code_cache_lookup(cache, bus, helper_pc, nullptr, 0);
  check(reprotected != nullptr &&
            code_cache_compile_jit(cache, bus, reprotected),
        "low-RAM helper recompiles after map change");
  check(bus->low_ram_protected && !bus->low_ram_dirty &&
            reprotected->jit_chain_entry != nullptr,
        "map change re-enables low-RAM protection");

  // A JIT fastmem store into protected low RAM takes the same fault path and
  // is not mispatched as a checked-memory stub.
  u32 const writer_pc = 0x001A0000u;
  u32 const data_addr = 0x00003000u;
  pos = writer_pc;
  emit(encode_i(0x0D, 0, 10, data_addr)); // ori t2, zero, 0x3000
  emit(encode_i(0x09, 0, 11, 0x77));      // addiu t3, zero, 0x77
  emit(encode_i(0x2B, 10, 11, 0));        // sw t3, 0(t2)
  emit(encode_j(0x02, writer_pc));
  emit(0);
  CachedBlock* writer_block =
      code_cache_lookup(cache, bus, writer_pc, nullptr, 0);
  check(writer_block != nullptr &&
            code_cache_compile_jit(cache, bus, writer_block),
        "low-RAM writer block compiled");
  reset_cpu_for_program(machine, writer_pc);
  cache->jit->bind(cache->jit->ctx, bus);
  u32 const jit_cycles =
      ((u32 (*)(Cpu*, Bus*, CodeCache*, u64))writer_block->jit_entry)(
          &machine->cpu, bus, cache, 0);
  cache->jit->unbind(cache->jit->ctx);
  Cpu const writer_cpu = machine->cpu;
  u32 const stored = bus_read32(bus, data_addr);
  check(!bus->low_ram_protected && bus->low_ram_dirty &&
            bus->low_ram_generation >= generation + 2 && stored == 0x77u &&
            writer_cpu.gpr[11] == 0x77u,
        "JIT fastmem low-RAM store completes after protecting fault");
  check(reprotected->jit_chain_entry == nullptr,
        "low-RAM write clears compiled chain entries");
  bus_write32(bus, data_addr, 0);
  reset_cpu_for_program(machine, writer_pc);
  u32 const ref_cycles = cpu_run_block(&machine->cpu, bus, writer_block);
  check_cpu_same(&writer_cpu, &machine->cpu,
                 "low-RAM writer matches interpreter");
  check(jit_cycles == ref_cycles, "low-RAM writer cycles match");
  check(bus_read32(bus, data_addr) == 0x77u, "writer reference store");

  machine_destroy(machine);
  arena_destroy(arena);
}
#endif

#if SLOP_ENABLE_JIT
void test_jit_compiled_block_list_flush() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Bus* bus = &machine->bus;
  CodeCache* cache = &machine->cache;
  cache->jit = jit_create(machine->persistent);
  check(cache->jit != nullptr, "compiled-list JIT created");
  cpu_run_until(&machine->cpu, bus, cache, 0, {});

  u32 const pc_a = 0x001B0000u;
  u32 const pc_b = 0x001B0040u;
  for (u32 pc : {pc_a, pc_b}) {
    bus_write32(bus, pc + 0, encode_i(0x09, 8, 8, 1)); // addiu t0,t0,1
    bus_write32(bus, pc + 4, encode_j(0x02, pc));
    bus_write32(bus, pc + 8, 0);
  }
  CachedBlock* block_a = code_cache_lookup(cache, bus, pc_a, nullptr, 0);
  CachedBlock* block_b = code_cache_lookup(cache, bus, pc_b, nullptr, 0);
  check(block_a != nullptr && block_b != nullptr &&
            code_cache_compile_jit(cache, bus, block_a) &&
            code_cache_compile_jit(cache, bus, block_b),
        "compiled-list initial blocks compiled");
  check(cache->compiled_count == 2,
        "compiled list tracks initial compiled blocks");
  check(block_a->compiled_index != BLOCK_NO_INDEX &&
            block_b->compiled_index != BLOCK_NO_INDEX,
        "compiled blocks have list positions");
  void* const b_entry = block_b->jit_entry;

  bus_write32(bus, 0xFFFE0130u, 0); // guest FlushCache
  bus->immediate = false;
  cpu_run_until(&machine->cpu, bus, cache, 0, {});
  check(cache->compiled_count == 2 && block_a->jit_entry != nullptr &&
            block_b->jit_entry != nullptr,
        "FlushCache retains unchanged compiled blocks");

  bus_write32(bus, pc_a, encode_i(0x09, 8, 8, 2));
  bus->code_generation++;
  cpu_run_until(&machine->cpu, bus, cache, 0, {});
  check(cache->compiled_count == 1 && block_a->jit_entry == nullptr &&
            block_a->compiled_index == BLOCK_NO_INDEX &&
            block_b->jit_entry == b_entry &&
            block_b->compiled_index < cache->compiled_count,
        "compiled list removes only invalidated block");

  check(code_cache_lookup(cache, bus, pc_a, nullptr, 0) != nullptr &&
            code_cache_compile_jit(cache, bus, block_a),
        "invalidated block recompiles");
  check(cache->compiled_count == 2, "recompiled block rejoins compiled list");

  bus_set_ram_mirror_size(bus, BUS_RAM_SIZE);
  cpu_run_until(&machine->cpu, bus, cache, 0, {});
  check(cache->compiled_count == 0 && block_a->jit_entry == nullptr &&
            block_b->jit_entry == nullptr,
        "mapping change clears compiled list");

  machine_destroy(machine);
  arena_destroy(arena);
}
#endif
