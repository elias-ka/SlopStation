#pragma once

#include "base.h"
#include "bit_field.h"
#include "memory_card.h"
#include "pad.h"

// ps1_docs/sio/serialinterfacessio.md
enum : u32 {
  SIO0_BASE = 0x1F801040,
  SIO0_SIZE = 0x10,
  SIO0_IO_OFFSET = SIO0_BASE - 0x1F801000,

  SIO0_OFFSET_DR = 0x0,
  SIO0_OFFSET_STAT = 0x4,
  SIO0_OFFSET_MODE = 0x8,
  SIO0_OFFSET_CTRL = 0xA,
  SIO0_OFFSET_BAUD = 0xE,
};

enum : u32 {
  SIO0_STAT_TX_READY = 1u << 0,
  SIO0_STAT_RX_READY = 1u << 1,
  SIO0_STAT_TX_IDLE = 1u << 2,
  SIO0_STAT_DSR = 1u << 7,
  SIO0_STAT_IRQ = 1u << 9,
};

// SIO0 control register (CTRL). ps1_docs/sio/serialinterfacessio.md
union Sio0ControlBits {
  u16 value;
  BitField<0, 1, u16> tx_enable;
  BitField<1, 1, u16> chip_select;
  BitField<2, 1, u16> rx_enable;
  BitField<4, 1, u16> ack;
  BitField<6, 1, u16> reset;
  BitField<10, 1, u16> tx_irq_enable;
  BitField<11, 1, u16> rx_irq_enable;
  BitField<12, 1, u16> ack_irq_enable;
  BitField<13, 1, u16> port_select;
};

// The address byte selects the device; the reply is exchanged in the same
// service pass and the controller interrupt follows a cycle window later.
// ps1_docs/sio/serialinterfacessio.md and controller request timing.
inline constexpr u32 SIO0_TRANSFER_CYCLES = 1500;

// The emulated pad is a CTP2.0 DualShock: it boots in digital mode and uses
// 5A 41h / 5A 73h in normal mode and 5A F3h in configuration mode.
// ps1_docs/sio/controllersandmemorycards/controllers-standard-digital-analog-controllers.md
enum class PadMode : u8 {
  Digital,
  Analog,
};

struct Pad {
  PadState state;     // latched at the address byte
  PadOutput output;   // last published mode and motor state
  PadMode mode;
  u8 config_lock;     // command 44h lock byte
  u8 command;         // active read/configuration command
  u8 phase;
  u8 tx;
  u8 actuator_map[6]; // command 4Dh alignment; FFh = unmapped
  u8 align_pending[6];
  u8 motor_bytes[6];  // command bytes after TAP for rumble decoding
  u8 reply_data[6];   // configuration replies after 5A
  u8 pending_mode;
  u8 pending_lock;
  bool pending_mode_valid;
  bool config_exit_pending;
  bool config_packet;
  bool config_mode;
  bool legacy_rumble;
  bool generation_valid;
  u32 seen_generation;
  bool ack;
  bool present;
};

struct Sio0Port {
  Pad pad;
  MemoryCard card;
};

enum class Sio0Device : u8 {
  None,
  Pad,
  Card,
};

struct Sio0 {
  u16 mode;
  Sio0ControlBits control;
  u16 baud;

  bool irq;        // STAT.9, stays requested until CTRL.4
  bool ack;        // STAT.7, live /ACK input
  bool rx_pending; // STAT.1
  u8 rx;
  u32 irq_wait_cycles; // cycles until the ACK interrupt is requested

  PadInputFn pad_input;
  void* pad_input_ctx;
  PadOutputFn pad_output;
  void* pad_output_ctx;

  Sio0Device active;
  Sio0Port port[2];
};

void sio0_reset(Sio0* sio0);

// Offsets are relative to SIO0_BASE.
u32 sio0_read(Sio0* sio0, u32 offset, u32 width);
void sio0_write(Sio0* sio0, u32 offset, u32 value, u32 width);

// Advances the controller interrupt timing. Returns true while interrupt
// source 7 is requested.
bool sio0_step(Sio0* sio0, u32 cycles);

// Cycles until the armed controller transfer window expires, or 0xFFFFFFFFu
// when no window is pending.
u32 sio0_next_event_cycles(Sio0 const* sio0);
