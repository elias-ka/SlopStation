#pragma once

#include "base.h"
#include "bit_field.h"
#include "execution_stats.h"

struct Bus;

// Straight-line instruction blocks decoded from guest memory. The block runner
// keeps the per-instruction architectural semantics of `cpu_step`; only the
// fetch and decode are cached.
enum : u32 {
  BLOCK_CACHE_BLOCKS = 16384,
  BLOCK_MAX_OPS = 24,
  BLOCK_NO_SLOT = 0xFF,
  BLOCK_NO_INDEX = 0xFFFF,
  BLOCK_ICACHE_LINES = 256,
  // Three KUSEG/KSEG0/KSEG1 aliases over the cacheable physical spans: RAM
  // mirrors up to 16 MiB and the 4 MiB BIOS mirror. Each used 4 KiB chunk
  // lazily gets a direct per-word slot LUT, so pages with no blocks cost only
  // one pointer and sparse code pages allocate 2 KiB per touched chunk instead
  // of 32 KiB for the whole 64 KiB page.
  BLOCK_CHUNK_SHIFT = 12,
  BLOCK_CHUNK_SIZE = 1u << BLOCK_CHUNK_SHIFT,
  BLOCK_CHUNK_SLOT_COUNT = BLOCK_CHUNK_SIZE >> 2,
  BLOCK_CHUNK_RAM_PAGES = 0x1000000u >> BLOCK_CHUNK_SHIFT,
  BLOCK_CHUNK_BIOS_PAGES = 0x400000u >> BLOCK_CHUNK_SHIFT,
  BLOCK_CHUNK_PAGES_PER_SEGMENT = BLOCK_CHUNK_RAM_PAGES +
      BLOCK_CHUNK_BIOS_PAGES,
  BLOCK_PAGE_LUT_SIZE = 3u * BLOCK_CHUNK_PAGES_PER_SEGMENT,
  // Compile a block on first entry. The block interpreter remains the fallback
  // if compilation is unavailable or fails.
  BLOCK_JIT_HOT_THRESHOLD = 1,
};

enum class BlockOp : u8 {
  Illegal,
  Nop,
  Sll,
  Srl,
  Sra,
  Sllv,
  Srlv,
  Srav,
  Jr,
  Jalr,
  Syscall,
  Break,
  Mfhi,
  Mthi,
  Mflo,
  Mtlo,
  Mult,
  Multu,
  Div,
  Divu,
  Add,
  Addu,
  Sub,
  Subu,
  And,
  Or,
  Xor,
  Nor,
  Slt,
  Sltu,
  Regimm,
  J,
  Jal,
  Beq,
  Bne,
  Blez,
  Bgtz,
  Addi,
  Addiu,
  Slti,
  Sltiu,
  Andi,
  Ori,
  Xori,
  Lui,
  Cop0,
  Cop1,
  Cop2,
  Cop3,
  Bc2,
  Lb,
  Lh,
  Lwl,
  Lw,
  Lbu,
  Lhu,
  Lwr,
  Sb,
  Sh,
  Swl,
  Sw,
  Swr,
  Lwc0,
  Lwc1,
  Lwc2,
  Lwc3,
  Swc0,
  Swc1,
  Swc2,
  Swc3,
};

enum : u8 {
  BLOCK_OP_DELAY_SLOT = 1u << 0,
  BLOCK_OP_STORE = 1u << 1,
  BLOCK_OP_LOADS = 1u << 2,
  // The op is a delay slot whose taken branch leaves the extended block.
  BLOCK_OP_SIDE_EXIT = 1u << 4,
  // The block runner can execute this op with BlockState bookkeeping alone.
  BLOCK_OP_LOCAL = 1u << 5,
};

inline constexpr u64 BLOCK_LOCAL_OP_MASK = 0x001FDFFFA003FEull;
inline constexpr u32 BLOCK_LOCAL_OP_BITS = 64;

constexpr bool block_op_is_local(BlockOp op_id) {
  // The mask is the local set: Nop, the register and immediate ALU ops, and
  // the branch/jump ops handled by BlockState.
  u32 id = (u32)op_id;
  return id < BLOCK_LOCAL_OP_BITS && ((BLOCK_LOCAL_OP_MASK >> id) & 1u) != 0;
}

// How a load's result reaches its destination, decided from the successor.
enum : u8 {
  BLOCK_LOAD_DELAYED = 0,
  BLOCK_LOAD_IMMEDIATE = 1,
  BLOCK_LOAD_CANCEL = 2,
};

// One decoded instruction. Operand fields mirror the instruction encoding
// (ps1_docs/cpu/cpuspecifications.md) and are packed into two viewed words;
// `aux` holds the sign-extended immediate, absolute jump target, or GTE
// command, precomputed by the decoder. The register-read mask the JIT
// liveness pass needs is derived on demand via op_reads_reg, not stored.
struct CachedOp {
  u32 aux; // sign-extended imm, absolute target, or GTE command
  union {
    BitField<0, 7, BlockOp, u32> id;
    BitField<7, 5, u32> rs;
    BitField<12, 5, u32> rt;
    BitField<17, 5, u32> rd;
    BitField<22, 5, u32> sa;
  };
  union {
    BitField<0, 6, u32> funct;
    BitField<6, 6, u32> writes_reg; // 0..31, or 32 for none
    BitField<12, 6, u32> flags;
    BitField<18, 6, u32> fetch_cycles;
    BitField<24, 2, u32> load_mode;
  };
};

static_assert(sizeof(CachedOp) == 12, "CachedOp packing changed size");

// State of the optional host-code backend for one cached block. The block
// interpreter remains the fallback whenever this is not `Compiled`.
enum class JitState : u8 {
  None,
  Compiled,
  Rejected,
};

enum : u8 {
  BLOCK_FLAG_TRACE = 1u << 0,     // built with the extended fall-through policy
  BLOCK_FLAG_LOW_RAM = 1u << 1,   // revalidated from low RAM on every lookup
  BLOCK_FLAG_WRITES_SR = 1u << 2, // can change COP0 SR (mtc0 SR or RFE)
  BLOCK_FLAG_RESIDENT = 1u << 3,  // has a slot in the per-chunk LUT
  BLOCK_FLAG_ENDS_CALL = 1u << 4, // terminal control is Jal/Jalr
  BLOCK_FLAG_ENDS_RETURN = 1u << 5, // terminal control is Jr
  // Pure self-loop poll candidate: fast-forward eligible when an iteration
  // leaves architectural state unchanged and its loads are side-effect free.
  BLOCK_FLAG_SPIN = 1u << 6,
};

enum : u32 { JIT_RETURN_STACK_SLOTS = 16 };

struct CachedBlock {
  u32 pc;
  u32 generation;
  u32 map_generation;
  // I-cache epoch when this block last entered through the line model; a
  // chained transition checks it against CodeCache::icache_epoch.
  u32 icache_epoch;
  u8 count;
  u8 slot_index;
  u8 side_exit_count;
  u8 flags;      // BLOCK_FLAG_*
  u16 page_next; // next free block index, or BLOCK_NO_INDEX
  CachedOp ops[BLOCK_MAX_OPS];
  u32 words[BLOCK_MAX_OPS]; // flush revalidation

  // Optional JIT code. `jit_entry` is null until the block is compiled and
  // is the full entry used by the runner and the differential tests.
  // `jit_chain_entry` skips the root register frame and is used only from
  // generated block ends. `hot` counts executions before compilation.
  void* jit_entry;
  void* jit_chain_entry;
  // RX base of this block's compiled span in the backend registry, or null.
  // Stable across registry compaction; used to retire the span on eviction.
  void* jit_span_rx;
  // RX address of the block body after the root trampoline, or null when not
  // compiled. The shared root prologue jumps here after saving the frame.
  void* jit_body_entry;
  // Last resolved successor for the block-end fast path. The tag is checked
  // by generated code so a reused block slot cannot be entered. The
  // interpreter's block runner uses `chain_block` the same way when no JIT
  // backend is attached, so both paths validate the target's PC and
  // generations before entering it.
  u32 jit_next_pc;
  u32 jit_next_pc2;
  u16 hot;
  JitState jit_state;
  u16 compiled_index; // index in CodeCache::compiled_blocks, or BLOCK_NO_INDEX
  CachedBlock* jit_next_block;
  CachedBlock* jit_next_block2;
  CachedBlock* chain_block;
};

static_assert(sizeof(CachedBlock) == 480, "CachedBlock packing changed size");

// Host-code backend over CachedBlock. The core owns only this table pointer;
// the JIT library fills it in. A null `CodeCache::jit` means the JIT is off.
struct JitBackend {
  void* ctx;
  void* (*compile)(void* ctx, Bus* bus, CachedBlock* block);
  void (*flush)(void* ctx);
  // Binds the running machine for fault recovery on this thread.
  void (*bind)(void* ctx, Bus* bus);
  void (*unbind)(void* ctx);
  // Clears the guest PCs that faulted under the previous mapping.
  void (*clear_slow)(void* ctx);
  // Marks the span at `span_rx` retired after its block was evicted. Memory
  // is released only at the next run-entry reclaim, where no JIT code runs.
  void (*retire)(void* ctx, void* span_rx);
  // Releases retired spans and compacts the registries. No-op when nothing
  // is retired; called between runs, before binding.
  void (*reclaim)(void* ctx);
};

struct CodeCache {
  CachedBlock* blocks;
  u32 block_count;
  bool enabled; // false runs the single-step path inside the scheduler
  // Opt-in extended blocks: follow the fall-through of a safe conditional
  // branch and turn the taken path into a side exit.
  bool trace;
  // Debug/benchmark switch: keep compiled blocks but return to the runner at
  // every block boundary instead of chaining.
  bool no_chain;
  JitBackend* jit;

  // JIT bookkeeping shared with chained blocks. `jit_generation` mirrors the
  // bus code generation and `jit_map_generation` the map generation; the watch
  // list lets the chain resolver refuse an observation PC.
  u32 jit_generation;
  u32 jit_map_generation;
  u32 const* jit_watch_pc;
  iz jit_watch_count;
  // Shared return-address stack. `jit_ras_top` is the next push index; a Jr
  // block validates and pops the newest matching pc/block pair.
  u32 jit_ras_top;
  u32 jit_ras_pc[JIT_RETURN_STACK_SLOTS];
  CachedBlock* jit_ras_block[JIT_RETURN_STACK_SLOTS];
  // Compact list of block indices currently in JitState::Compiled. Generation
  // reconciliation and map invalidation iterate this list rather than the full
  // fixed slot table.
  u16* compiled_blocks;
  u32 compiled_count;

  // Optional execution-tier attribution. Null on normal runs.
  ExecutionStats* stats;

  // Per-chunk block-slot LUTs indexed by segment alias and physical chunk.
  // A chunk's direct slot array is allocated lazily on first insert and
  // recycled through `free_chunk` when its last resident block is evicted.
  u16** block_pages;
  u16* free_chunk;
  Arena* arena;
  u16 free_block;
  u16 evict_cursor;
  // One bit per 4-byte word of physical RAM. A set bit marks a word that an
  // executed cached block covered, so a DMA write to that word can retire the
  // affected block instead of returning stale code indefinitely.
  u8* ram_code_bits;
  // Direct-mapped R3000 i-cache tag state: 256 lines of 16 bytes, indexed by
  // address bits [11:4] and tagged by physical address bits above bit 11.
  // Stores do not modify these tags (ps1_docs/system/memorymap.md); a later
  // fetch with a different tag replaces the line, so a cached block whose
  // line was evicted revalidates against RAM on its next entry.
  u32 icache_line[BLOCK_ICACHE_LINES];
  u32 icache_epoch;
  u32 icache_code_generation;
  bool icache_active;
};

// True when `op` reads guest register `reg`. Used by the builder's load-delay
// pass and by JIT liveness at compile time.
bool op_reads_reg(CachedOp const* op, u32 reg);

void code_cache_init(CodeCache* cache, Arena* arena);
CachedBlock* code_cache_lookup(CodeCache* cache, Bus* bus, u32 pc,
                               u32 const* watch_pc, iz watch_count);

// Resolves a speculative successor (the JIT return-address stack hint) without
// occupying an i-cache line; the block is still validated when actually
// entered, so a hint cannot evict or mark live lines.
CachedBlock* code_cache_lookup_hint(CodeCache* cache, Bus* bus, u32 pc,
                                    u32 const* watch_pc, iz watch_count);

// A DMA transfer writes RAM behind the CPU's instruction path. If any word in
// this contiguous run of `words` 32-bit physical-RAM words belonged to an
// executed cached block, advance the code generation so the block revalidates
// or rebuilds instead of serving cleared code forever.
void code_cache_note_dma_ram_range(CodeCache* cache, Bus* bus, u32 address,
                                   u32 words);

// A protected low-RAM store faulted. Chain entries for low-RAM blocks are
// dropped immediately; when the written word covers cached code, advance the
// code generation so the next session retires/revalidates affected blocks.
void code_cache_note_low_ram_write(CodeCache* cache, Bus* bus, u32 address);

// Models instruction fetches for a cached block about to execute. Updates the
// 256 direct-mapped i-cache line tags and advances cache->icache_epoch when a
// line changes. Returns false when a refilled line no longer matches the
// block's cached instruction words, telling the caller to rebuild the block.
bool code_cache_icache_enter(CodeCache* cache, Bus* bus, CachedBlock* block);

// Single-step instruction fetch through a cached address: occupies the line
// slot (possibly evicting a cached block's line) without decoding a block.
void code_cache_icache_fetch(CodeCache* cache, Bus* bus, u32 pc);

// Compiles an eligible block through the attached JIT backend using the
// first-entry compile path. Returns true when the block has a root entry.
bool code_cache_compile_jit(CodeCache* cache, Bus* bus, CachedBlock* block);

// True when the cached block's instruction words still match guest RAM.
bool code_cache_words_match(CachedBlock const* block, Bus* bus);

// Recomputes each cached op's fetch cycle cost from the current bus cost
// table. Returns true when any op changed.
bool code_cache_refresh_fetch_cycles(Bus* bus, CachedBlock* block);

// Decodes a cached block's raw instruction words into a compiler-local op
// buffer for the JIT so host code generation does not depend on persistent
// decoded-op IR.
void code_cache_decode_jit_ops(Bus* bus, CachedBlock const* block,
                               CachedOp* out_ops);

// Clears the optional compiled-code state attached to one block. Kept in one
// place so the map-changed, build, and retired-block paths cannot drift apart.
void code_cache_clear_jit_state(CachedBlock* block);

// Removes one entry from the compact compiled-block list and marks the block
// unlinked.
void code_cache_compiled_remove(CodeCache* cache, CachedBlock* block);
