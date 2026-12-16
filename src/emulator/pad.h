#pragma once

#include "base.h"

// Digital controller switch bits, active low: 0 = pressed.
// ps1_docs/sio/controllersandmemorycards/controllers-standard-digital-analog-controllers.md
enum : u16 {
  PAD_BUTTON_SELECT = 1u << 0,
  PAD_BUTTON_L3 = 1u << 1,
  PAD_BUTTON_R3 = 1u << 2,
  PAD_BUTTON_START = 1u << 3,
  PAD_BUTTON_UP = 1u << 4,
  PAD_BUTTON_RIGHT = 1u << 5,
  PAD_BUTTON_DOWN = 1u << 6,
  PAD_BUTTON_LEFT = 1u << 7,
  PAD_BUTTON_L2 = 1u << 8,
  PAD_BUTTON_R2 = 1u << 9,
  PAD_BUTTON_L1 = 1u << 10,
  PAD_BUTTON_R1 = 1u << 11,
  PAD_BUTTON_TRIANGLE = 1u << 12,
  PAD_BUTTON_CIRCLE = 1u << 13,
  PAD_BUTTON_CROSS = 1u << 14,
  PAD_BUTTON_SQUARE = 1u << 15,
};

inline constexpr u16 PAD_BUTTONS_RELEASED = 0xFFFF;
inline constexpr u8 PAD_ANALOG_CENTER = 0x80;

// Complete host sample for one controller port, latched at the controller
// address byte. Analog axes use the DualShock ADC range: 00h left/up,
// 80h centered, FFh right/down. A change in analog_generation is a host
// Analog-button request, consumed once per pad.
struct PadState {
  u16 buttons = PAD_BUTTONS_RELEASED;
  u8 right_x = PAD_ANALOG_CENTER;
  u8 right_y = PAD_ANALOG_CENTER;
  u8 left_x = PAD_ANALOG_CENTER;
  u8 left_y = PAD_ANALOG_CENTER;
  u32 analog_generation = 0;
};

// State the emulated pad publishes back to the host: rumble motors, current
// mode, and whether software locked the mode. `large` is the 00h..FFh large
// motor speed, `small` the small motor's on/off state.
struct PadOutput {
  u8 large = 0;
  bool small = false;
  bool analog = false;
  bool mode_locked = false;
};

inline bool pad_output_equal(PadOutput const& a, PadOutput const& b) {
  return a.large == b.large && a.small == b.small && a.analog == b.analog &&
         a.mode_locked == b.mode_locked;
}

// Returns the current sample for `port`. The emulator calls this once per
// accepted controller address, so the host does not need to latch anything.
using PadInputFn = PadState (*)(void* ctx, u32 port);

// Called when a port's visible motor or mode state changes.
using PadOutputFn = void (*)(void* ctx, u32 port, PadOutput output);
