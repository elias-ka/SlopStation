#pragma once

#include "base.h"

// 15-bit PS1 color helpers. Each channel is 5 bits; expansion replicates the
// top bits so full white maps to 255. ps1_docs/gpu/video-memory-vram.md
inline constexpr u32 COLOR15_CHANNEL_MAX = 0x1Fu;

inline u32 expand5(u32 value) { return (value << 3) | (value >> 2); }

inline u32 color15_red(u16 color) { return (u32)color & COLOR15_CHANNEL_MAX; }

inline u32 color15_green(u16 color) {
  return ((u32)color >> 5) & COLOR15_CHANNEL_MAX;
}

inline u32 color15_blue(u16 color) {
  return ((u32)color >> 10) & COLOR15_CHANNEL_MAX;
}

// Packs three 5-bit channels into a 15-bit VRAM color word.
inline u16 pack_color15(u32 red5, u32 green5, u32 blue5) {
  return (u16)(red5 | (green5 << 5) | (blue5 << 10));
}

// Packs 0x00BBGGRR into a 15-bit VRAM color.
inline u16 color_15(u32 rgb) {
  return pack_color15((rgb >> 3) & COLOR15_CHANNEL_MAX,
                      (rgb >> 11) & COLOR15_CHANNEL_MAX,
                      (rgb >> 19) & COLOR15_CHANNEL_MAX);
}
