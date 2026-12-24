#pragma once

#include "base.h"
#include "bus.h"
#include "gte.h"

enum : u32 {
  CPU_RESET_PC = 0xBFC00000,
  CPU_EXCEPTION_VECTOR = 0x80000080,
};

enum : u32 {
  EXC_INT = 0,
  EXC_MOD = 1,
  EXC_TLBL = 2,
  EXC_TLBS = 3,
  EXC_ADEL = 4,
  EXC_ADES = 5,
  EXC_IBE = 6,
  EXC_DBE = 7,
  EXC_SYS = 8,
  EXC_BP = 9,
  EXC_RI = 10,
  EXC_CPU = 11,
  EXC_OVF = 12,
};

enum : u32 {
  COP0_BADVADDR = 8,
  COP0_SR = 12,
  COP0_CAUSE = 13,
  COP0_EPC = 14,
  COP0_PRID = 15,
};

// Documented processor revision for the PS1 CPU core.
// ps1_docs/cpu/cpuspecifications.md (cop0r15 - PRID)
inline constexpr u32 CPU_PRID_VALUE = 0x00000002;

enum : u32 {
  SR_IEC = 0x00000001,
  SR_ISC = 0x00010000,
  SR_CU0 = 0x10000000,
  SR_CU1 = 0x20000000,
  SR_CU2 = 0x40000000,
  SR_CU3 = 0x80000000,
  SR_MODE_MASK = 0x0000003F,
  SR_MODE_STACK_MASK = 0x0000000F,
  SR_MODE_SHIFT = 2,
  CAUSE_BD = 0x80000000,
  CAUSE_BT = 0x40000000,
  CAUSE_CE_MASK = 0x30000000,
  CAUSE_CE_SHIFT = 28,
  CAUSE_IP0 = 0x00000100,
  CAUSE_IP1 = 0x00000200,
  CAUSE_IP2 = 0x00000400,
  CAUSE_IP_MASK = CAUSE_IP0 | CAUSE_IP1 | CAUSE_IP2,
  CAUSE_CODE_MASK = 0x0000007C,
  CAUSE_CODE_SHIFT = 2,
};

enum : u32 {
  INST_RS_SHIFT = 21,
  INST_RT_SHIFT = 16,
  INST_RD_SHIFT = 11,
  INST_SA_SHIFT = 6,
  INST_REG_MASK = 31u,
  INST_IMM_MASK = 0xFFFFu,
  INST_TARGET_MASK = 0x03FFFFFFu,
  INST_FUNCT_MASK = 0x3Fu,
};

// Decoded operand fields. Shared by the single-step path and the block builder
// so both decode the instruction word the same way.
struct InstFields {
  u32 rs;
  u32 rt;
  u32 rd;
  u32 sa;
  u32 imm;    // raw 16-bit immediate
  u32 target; // raw 26-bit jump target
  u32 funct;  // low 6 bits: SPECIAL function or COP0 function
};

static inline InstFields decode_fields(u32 inst) {
  return {
      (inst >> INST_RS_SHIFT) & INST_REG_MASK,
      (inst >> INST_RT_SHIFT) & INST_REG_MASK,
      (inst >> INST_RD_SHIFT) & INST_REG_MASK,
      (inst >> INST_SA_SHIFT) & INST_REG_MASK,
      inst & INST_IMM_MASK,
      inst & INST_TARGET_MASK,
      inst & INST_FUNCT_MASK,
  };
}

static inline u32 imm_se(InstFields f) { return (u32)(s32)(s16)f.imm; }

struct PendingLoad {
  u32 reg;
  u32 value;
  bool valid;
};

struct Cpu {
  u32 gpr[32];
  // r16-r31 are writable garbage registers; keeping all 32 in bounds stops
  // mtc0 from writing into the GTE. ps1_docs/cpu/cpuspecifications.md
  u32 cop0[32];
  Gte gte;

  u32 hi;
  u32 lo;
  u32 pc;
  u32 next_pc;
  u32 current_pc;
  u32 cycles;
  u64 cycles_total;
  u64 muldiv_ready;

  // Registers written by the instruction being executed. A pending load to a
  // written register is discarded instead of committed at end of step.
  u32 written_mask;
  // Cached result of the block-entry interrupt predicate (SR.IEC && masked
  // CAUSE bit). Refreshed wherever SR or CAUSE can change in a guest step:
  // reset, mtc0 SR/CAUSE, rfe, exception entry, and run entry (external
  // debugger or host writes). The block scheduler pays one load and branch
  // instead of recomputing the predicate per block.
  u32 irq_pending;

  bool in_delay_slot;
  bool delay_next;
  bool exception_taken;
  // Whether the branch whose delay slot is executing was taken, for
  // CAUSE.BT when an exception lands in that slot.
  bool branch_taken;
  // Isolated-mode i-cache storage. Only the locations that COP0 SR.IsC
  // accesses can reach are modeled; refill and line-valid timing are not.
  // ps1_docs/system/memorycontrol.md ("FFFE0130h - BCC").
  u32 icache_code[1024];
  u32 icache_tag[256];
  PendingLoad pending_load;
  PendingLoad previous_load;
};

void cpu_reset(Cpu* cpu);
u32 cpu_step(Cpu* cpu, Bus* bus);

struct CpuWatch {
  u32 const* pc;
  iz count;
  // Set by the caller after it has observed the current watch PC. The next
  // run then executes that instruction instead of returning again.
  bool* ack;
  // Optional open-addressed set over the watch PCs, built by
  // `cpu_watch_hash_build`. Entries are `pc | 1` (watch PCs are word-aligned)
  // and zero is empty. Null falls back to scanning the array.
  u32 const* hash;
};

// Watch-set table size. The machine registers at most 16 observation PCs, so
// the table stays below half full and the average probe is one slot.
enum : u32 { CPU_WATCH_HASH_SLOTS = 64 };

// Builds `slots` from `pc`/`count`. Returns false when the list is longer than
// the table can hold at a 50% load factor; callers then keep the linear scan.
bool cpu_watch_hash_build(u32 const* pc, iz count, u32* slots);

struct CodeCache;
struct CachedBlock;
struct CachedOp;

enum class CpuRunStop : u8 {
  Budget,
  WatchPc,
  Immediate,
  // A guest mapping or code-generation change needs the enclosing run session
  // to reconcile the JIT before prepared execution can continue.
  CacheInvalidated,
};

// Public one-call entry used by tests and tools: prepares a session, runs the
// CPU until `deadline`, and tears the session down.
CpuRunStop cpu_run_until(Cpu* cpu, Bus* bus, CodeCache* cache, u64 deadline,
                         CpuWatch watch);

// Scheduled-run session entries. `machine_run` prepares once around its
// deadline loop so per-deadline execution does not reclaim/bind/unbind the JIT
// or refresh the cached interrupt predicate. The prepared entry returns
// CacheInvalidated if a mapping/code-generation change requires the caller to
// end and begin a fresh session before continuing.
void cpu_run_session_begin(Cpu* cpu, Bus* bus, CodeCache* cache,
                           CpuWatch watch);
void cpu_run_session_end(Cpu* cpu, Bus* bus, CodeCache* cache);
CpuRunStop cpu_run_prepared(Cpu* cpu, Bus* bus, CodeCache* cache, u64 deadline,
                            CpuWatch watch);

// Executes one pre-decoded block and reports its consumed cycles. Exposed for
// the differential test; the scheduled path calls it internally.
u32 cpu_run_block(Cpu* cpu, Bus* bus, CachedBlock const* block);

// Result of executing one pre-decoded op through the shared helper entry.
// Zero means the access completed and compiled code may continue; nonzero
// tells the block runner to leave the block so the scheduler can take an
// exception or service an immediate device boundary.
enum class JitStepResult : u32 {
  Continue = 0,
  Immediate = 1,
  Exception = 2,
};

// Cold-path helpers for the JIT. They keep the interpreter's exception, bus,
// and cycle semantics in one place; generated code calls them only for
// ineligible or faulting accesses.
u32 cpu_jit_step_op(Cpu* cpu, Bus* bus, CachedBlock const* block, u32 index);
// Recomputes the cached block-entry interrupt predicate after a device handler
// changes the live interrupt line outside the normal scheduler service pass.
void cpu_refresh_irq_pending(Cpu* cpu);
// `size_sign` packs the access width in the low three bits and the sign
// extension flag in bit 3. This keeps the generated-code call within four
// register arguments on x64.
u32 cpu_jit_load(Cpu* cpu, Bus* bus, u32 addr, u32 size_sign);
bool cpu_jit_store(Cpu* cpu, Bus* bus, u32 addr, u32 size_sign, u32 value);
// Multiply/divide for the JIT. `kind` is 0=mult, 1=multu, 2=div, 3=divu.
// The caller has already added the op's fetch cycles to cycles_total.
void cpu_jit_muldiv(Cpu* cpu, u32 rs, u32 rt, u32 kind);
// Executes a COP2 command for the JIT. Returns false when CU2 is disabled and
// an exception was taken.
bool cpu_jit_gte(Cpu* cpu, u32 command, u32 pc);
