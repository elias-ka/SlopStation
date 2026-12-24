#pragma once

#include "base.h"

// 15-bit PS1 color helpers. Each channel is 5 bits; expansion replicates the
// top bits so full white maps to 255.
inline u32 expand5(u32 value) { return (value << 3) | (value >> 2); }

// Packs 0x00BBGGRR into a 15-bit VRAM color.
inline u16 color_15(u32 rgb) {
  return (u16)(((rgb >> 3) & 0x1Fu) | ((rgb >> 6) & 0x3E0u) |
               ((rgb >> 9) & 0x7C00u));
}
