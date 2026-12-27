#pragma once

#include "base.h"

// Optional execution-tier attribution for `slopstation_bench --stats`. The
// counters are null on normal runs, so the hot path pays only a pointer test at
// a block or raster boundary. Time is collected as raw counter ticks and
// converted once at report time. `now_ticks` and `ticks_per_second` are
// supplied by the benchmark; the core does not depend on the machine profiling
// clock.
struct ExecutionStats {
  u64 jit_cycles;
  u64 block_cycles;
  u64 precise_cycles;
  u64 ram_cycles;
  u64 bios_cycles;
  u64 low_ram_cycles;
  u64 scratch_cycles;
  u64 other_cycles;
  u64 jit_ticks;
  u64 block_ticks;
  u64 precise_ticks;
  u64 scheduler_ticks;
  u64 raster_ticks;
  u64 spin_cycles; // emulated cycles fast-forwarded in pure wait loops
  u64 total_ticks;
  u64 ticks_per_second;
  u64 (*now_ticks)(void);
};
