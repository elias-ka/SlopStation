#include "fast_boot.h"

// Shell copy/launch routine prologue. Wildcard bytes are masked out: the
// routine fills the shell source/destination and copy length in its prologue
// before calling the ROM copy helper.
static constexpr u8 SHELL_LAUNCH_PATTERN[32] = {
    0xE0, 0xFF, 0xBD, 0x27, // addiu sp, sp, -20h
    0x1C, 0x00, 0xBF, 0xAF, // sw ra, 1Ch(sp)
    0x20, 0x00, 0xA4, 0xAF, // sw a0, 20h(sp)
    0x00, 0x00, 0x05, 0x3C, // lui a1, 0xBFC1....
    0x00, 0x00, 0x06, 0x3C, // lui a2, 0x0006....
    0x00, 0x00, 0xC6, 0x34, // ori a2, a2, 0x7FF0
    0x00, 0x00, 0xA5, 0x34, // ori a1, a1, 0x8000
    0x00, 0x00, 0x00, 0x0F, // jal copy helper
};

static constexpr u8 SHELL_LAUNCH_MASK[32] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00,
    0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0xFF,
};

static_assert(sizeof(SHELL_LAUNCH_MASK) == sizeof(SHELL_LAUNCH_PATTERN),
              "shell launch pattern and mask must pair up");
static constexpr iz SHELL_LAUNCH_PATTERN_SIZE =
    (iz)sizeof(SHELL_LAUNCH_PATTERN);

// lui at, 0x1F80; lui t2, 0x0300; sw t2, 0x1814(at) (GP1(03h)=0 display
// enable); jr ra; nop.
static constexpr u8 SHELL_RETURN_STUB[FAST_BOOT_STUB_SIZE] = {
    0x80, 0x1F, 0x01, 0x3C, 0x00, 0x03, 0x0A, 0x3C, 0x14, 0x18,
    0x2A, 0xAC, 0x08, 0x00, 0xE0, 0x03, 0x00, 0x00, 0x00, 0x00,
};

static_assert((iz)sizeof(SHELL_RETURN_STUB) == FAST_BOOT_STUB_SIZE,
              "fast-boot stub size mismatch");

static bool shell_launch_at(u8 const* p) {
  for (iz i = 0; i < SHELL_LAUNCH_PATTERN_SIZE; i++) {
    if ((p[i] & SHELL_LAUNCH_MASK[i]) !=
        (SHELL_LAUNCH_PATTERN[i] & SHELL_LAUNCH_MASK[i])) {
      return false;
    }
  }
  return true;
}

bool fast_boot_find_shell_routine(u8 const* bios, iz len, iz* offset) {
  if (!bios || len < SHELL_LAUNCH_PATTERN_SIZE) {
    return false;
  }
  iz const last = len - SHELL_LAUNCH_PATTERN_SIZE;
  for (iz i = 0; i <= last; i++) {
    if (shell_launch_at(bios + i)) {
      if (offset) {
        *offset = i;
      }
      return true;
    }
  }
  return false;
}

void fast_boot_patch_stub(u8* bios, iz len, iz offset) {
  CHECK(bios);
  CHECK(offset >= 0);
  CHECK(offset + (iz)FAST_BOOT_STUB_SIZE <= len);
  mem_copy(bios + offset, SHELL_RETURN_STUB, (iz)FAST_BOOT_STUB_SIZE);
}
