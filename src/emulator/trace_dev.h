#pragma once

#include "base.h"

#include <cstdio>

// Opt-in device access trace used to find what a stuck game is polling. The
// trace records one GPU field only (the `--trace-field` window) so the file
// stays small enough to read by hand. It never changes emulated state.
//
// `openspec/changes/investigate-sotn-stall/design.md` records the format and
// the reasoning; `ps1_docs/system/iomap.md` lists the register windows.
inline constexpr u32 TRACE_DEV_PC_SLOTS = 4096;
inline constexpr u32 TRACE_DEV_LAST_PCS = 64;
inline constexpr u32 TRACE_DEV_TOP_PCS = 16;
inline constexpr u32 TRACE_DEV_MAX_LINES = 200000;

static_assert((TRACE_DEV_PC_SLOTS & (TRACE_DEV_PC_SLOTS - 1u)) == 0,
              "PC hash table size must be a power of two");

struct TraceDevPcEntry {
  u32 pc;
  u32 count; // zero marks a free slot
};

struct TraceDev {
  FILE* file;
  u32 field;      // the one field to record
  u32 lines;      // access lines written
  u32 pc_entries; // occupied table slots
  u32 pc_dropped; // samples lost to a full table
  u64 samples;    // block/deadline boundary PC samples
  bool cap_hit;
  bool finished; // the field-end section is already written
  TraceDevPcEntry pc_table[TRACE_DEV_PC_SLOTS];
  u32 last_pc[TRACE_DEV_LAST_PCS];
  u32 last_count;
  u32 last_head; // next ring slot to write
};

// Opens the trace file for `field`. Fails loudly when the path cannot be
// opened; the caller reports the error and stops.
bool trace_dev_open(TraceDev* trace, char const* path, u32 field);

// One device register access. `region` is a short name (`gpu`, `cd`, `spu`,
// `mdec`, `dma`, `sio`, `sio1`, `timer`, `irq`, `io`). Reads pass the returned
// value, writes the written value. Ignored once the field ends or the line cap
// is reached.
void trace_dev_access(TraceDev* trace, u32 field, u64 cycle, u32 pc,
                      char const* region, u32 offset, bool write, u32 value);

// One block/deadline boundary PC. Ignored once the field ends.
void trace_dev_sample(TraceDev* trace, u32 field, u32 pc);

// Writes the field-end section: the access summary, the hottest PCs, and the
// last PCs in order. Safe to call more than once.
void trace_dev_field_end(TraceDev* trace);

// Ends an unfinished field, closes the file, and prints the run summary.
void trace_dev_close(TraceDev* trace);
