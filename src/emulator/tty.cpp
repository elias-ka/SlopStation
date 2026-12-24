#include "tty.h"

#include "cpu.h"

enum : u32 {
  BIOS_PHYS_ADDRESS_MASK = 0x1FFFFFFFu,
  BIOS_TTY_ENTRY_A = 0xA0u,
  BIOS_TTY_ENTRY_B = 0xB0u,
  BIOS_TTY_CALL_PUTC = 0x3Cu,
  BIOS_TTY_CALL_PUTCHAR = 0x3Du,
  BIOS_TTY_ARG_REG = 4u,
  BIOS_TTY_CALL_REG = 9u,
};

void tty_reset(Tty* tty) {
  tty->len = 0;
  tty->overflow = false;
}

static void tty_putc(Tty* tty, char c) {
  if (tty->len >= (iz)sizeof(tty->data)) {
    tty->overflow = true;
    return;
  }
  tty->data[tty->len++] = c;
}

Str tty_str(Tty* tty) { return {(char const*)tty->data, tty->len}; }

bool tty_contains_from(Tty* tty, Str needle, iz* cursor) {
  DCHECK(tty);
  DCHECK(cursor);
  if (needle.len == 0) {
    *cursor = tty->len;
    return false;
  }
  iz start = *cursor;
  if (start > tty->len) {
    start = tty->len;
  }
  iz const overlap = needle.len - 1;
  start = start > overlap ? start - overlap : 0;

  Str const window = {(char const*)tty->data + start, tty->len - start};
  bool const found = str_contains(window, needle);
  *cursor = tty->len;
  return found;
}

void tty_poll_bios(Tty* tty, Cpu* cpu) {
  // BIOS TTY output captures the character argument at the putchar hook
  // entries A0h/3Ch and B0h/3Dh.
  u32 const pc = cpu->pc & BIOS_PHYS_ADDRESS_MASK;
  u32 const call = cpu->gpr[BIOS_TTY_CALL_REG];
  bool const putc = (pc == BIOS_TTY_ENTRY_A && call == BIOS_TTY_CALL_PUTC) ||
                    (pc == BIOS_TTY_ENTRY_B && call == BIOS_TTY_CALL_PUTCHAR);
  if (putc) {
    tty_putc(tty, (char)cpu->gpr[BIOS_TTY_ARG_REG]);
  }
}
