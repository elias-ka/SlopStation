#pragma once

#include "base.h"

struct Machine;

// The BIOS boot sequence lands here before the shell hands off; the emulator
// sideloads the PS-EXE at this point.
// See ps1_docs/kernelbios/ for the boot/shell handoff.
inline constexpr u32 SIDELOAD_HOOK_PC = 0x80030000;

// Emulated-cycle budget for the BIOS boot to reach the sideload hook.
inline constexpr u32 SIDELOAD_BOOT_BUDGET = 200'000'000;

struct SlopExe {
  u32 entry;
};

// True when the CPU sits at the RAM address the BIOS boot sequence reaches
// before handing off.
bool sideload_at_hook(u32 pc);

// Copies the guest payload into RAM and points the CPU at its entry point.
[[nodiscard]] bool slop_exe_load(Machine* machine, Str exe_data, SlopExe* out);
