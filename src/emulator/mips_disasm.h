#pragma once

#include "base.h"

// Display-only MIPS I disassembler. It formats the instruction subset
// slopstation executes and prints unknown encodings as .word.
void mips_disasm_word(u32 pc, u32 word, char* out, iz cap);
