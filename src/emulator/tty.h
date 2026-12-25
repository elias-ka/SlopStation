#pragma once

#include "base.h"

struct Cpu;

inline constexpr iz TTY_CAPACITY = 64 << 10;

// Low-RAM BIOS A/B function vectors that carry the TTY putchar calls.
// ps1_docs/kernelbios/memory-map.md
inline constexpr u32 BIOS_TTY_ENTRY_A = 0xA0u;
inline constexpr u32 BIOS_TTY_ENTRY_B = 0xB0u;

struct Tty {
  char data[TTY_CAPACITY];
  iz len;
  bool overflow;
};

void tty_reset(Tty* tty);
Str tty_str(Tty* tty);

// Incremental TTY search for polling after every instruction.
// `cursor` is owned by the caller and is advanced past the scanned bytes while
// retaining `needle.len - 1` bytes of overlap, so a marker split across two
// polls is still found. Cost is linear in newly captured output.
bool tty_contains_from(Tty* tty, Str needle, iz* cursor);

// Capture characters written through the BIOS TTY hooks.
void tty_poll_bios(Tty* tty, Cpu* cpu);
