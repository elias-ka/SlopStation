#include "sio0.h"

// SIO0 links the CPU to the controller and memory card sockets. Both devices
// share the data lines and are selected by the first byte of a packet.
// ps1_docs/sio/serialinterfacessio.md
// ps1_docs/sio/controllersandmemorycards/controller-and-memory-card-overview.md

// The emulated pad is a DualShock (CTP2.0, SCPH-1200 class). Replies and
// configuration commands follow:
// ps1_docs/sio/controllersandmemorycards/controllers-standard-digital-analog-controllers.md
// ps1_docs/sio/controllersandmemorycards/controllers-communication-sequence.md
// ps1_docs/sio/controllersandmemorycards/controllers-configuration-commands.md
// ps1_docs/sio/controllersandmemorycards/controllers-vibration-rumble-control.md

enum : u8 {
  PAD_ADDRESS = 0x01,
  SIO0_REPLY_NONE = 0xFF,
  PAD_ACTUATOR_UNMAPPED = 0xFF,
  PAD_ACTUATOR_SMALL = 0x00,
  PAD_ACTUATOR_LARGE = 0x01,
  PAD_CONFIG_ENTER = 0x01,
  PAD_CONFIG_EXIT = 0x00,
  PAD_LEGACY_RUMBLE_MASK = 0xC0,
  PAD_LEGACY_RUMBLE_CODE = 0x40,
  PAD_PHASE_IDLE = 0,
  PAD_PHASE_WAIT_COMMAND = 1,
  PAD_PHASE_WAIT_SECOND = 2,
  PAD_PHASE_FIRST_DATA = 3,
  PAD_PHASE_LAST = 8,
};

constexpr u32 SIO0_OFFSET_BAUD_BUS = 0xC;
constexpr u32 SIO0_NO_EVENT_CYCLES = 0xFFFFFFFFu;

enum : u8 {
  PAD_CMD_READ = 0x42,
  PAD_CMD_CONFIG = 0x43,
  PAD_CMD_SET_MAIN_MODE = 0x44,
  PAD_CMD_QUERY_MODEL = 0x45,
  PAD_CMD_QUERY_ACT = 0x46,
  PAD_CMD_QUERY_COMB = 0x47,
  PAD_CMD_QUERY_MODEL_ALT = 0x48,
  PAD_CMD_QUERY_MODE = 0x4C,
  PAD_CMD_SET_ACT_ALIGN = 0x4D,
  PAD_ID_DIGITAL = 0x41,
  PAD_ID_ANALOG = 0x73,
  PAD_ID_CONFIG = 0xF3,
  PAD_ID_HIGH = 0x5A,
};

static bool pad_locked(Pad const* pad) { return (pad->config_lock & 3u) == 3u; }

static u8 pad_id(Pad const* pad) {
  if (pad->config_mode) {
    return PAD_ID_CONFIG;
  }
  return pad->mode == PadMode::Analog ? PAD_ID_ANALOG : PAD_ID_DIGITAL;
}

static void pad_finish(Pad* pad) {
  pad->phase = PAD_PHASE_IDLE;
  pad->tx = SIO0_REPLY_NONE;
  pad->ack = false;
  pad->command = 0;
  pad->config_exit_pending = false;
}

static void pad_commit_output(Sio0* sio0, u32 port, Pad* pad, u8 large,
                              bool small) {
  PadOutput next{large, small, pad->mode == PadMode::Analog, pad_locked(pad)};
  if (pad_output_equal(next, pad->output)) {
    return;
  }
  pad->output = next;
  if (sio0->pad_output) {
    sio0->pad_output(sio0->pad_output_ctx, port, next);
  }
}

static void pad_reset_controller(Sio0* sio0, u32 port, Pad* pad) {
  PadOutput previous = pad->output;
  pad->state = {};
  pad->mode = PadMode::Digital;
  pad->config_lock = 0;
  pad->config_mode = false;
  pad->config_packet = false;
  pad->legacy_rumble = true;
  pad->pending_mode = 0;
  pad->pending_lock = 0;
  mem_set(pad->actuator_map, PAD_ACTUATOR_UNMAPPED,
          (iz)sizeof(pad->actuator_map));
  mem_zero(pad->align_pending, (iz)sizeof(pad->align_pending));
  mem_zero(pad->motor_bytes, (iz)sizeof(pad->motor_bytes));
  mem_zero(pad->reply_data, (iz)sizeof(pad->reply_data));
  pad->generation_valid = false;
  pad->seen_generation = 0;
  pad->output = {};
  pad_finish(pad);
  if (sio0->pad_output && !pad_output_equal(previous, pad->output)) {
    sio0->pad_output(sio0->pad_output_ctx, port, pad->output);
  }
}

// Resolves the motor bytes of a read packet using the current actuator map.
// Before any 4Dh mapping the legacy single-motor pattern applies; after it,
// mapped bytes control the small (on/off) and large (speed) motors. The
// initial all-FFh map is the legacy state, not an unmapped one.
static void pad_decode_motors(Sio0* sio0, u32 port, Pad* pad, u32 count) {
  u8 large = 0;
  bool small = false;
  if (pad->legacy_rumble) {
    u8 mot_low = pad->motor_bytes[0];
    u8 mot_high = pad->motor_bytes[1];
    small = (mot_low & PAD_LEGACY_RUMBLE_MASK) == PAD_LEGACY_RUMBLE_CODE &&
            (mot_high & 1u) != 0;
  } else {
    for (u32 i = 0; i < count && i < countof(pad->actuator_map); i++) {
      u8 actuator = pad->actuator_map[i];
      if (actuator == PAD_ACTUATOR_SMALL) {
        small = (pad->motor_bytes[i] & 1u) != 0;
      } else if (actuator == PAD_ACTUATOR_LARGE) {
        large = pad->motor_bytes[i];
      }
    }
  }
  pad_commit_output(sio0, port, pad, large, small);
}

static void pad_latch_host(Sio0* sio0, u32 port, Pad* pad) {
  PadState sample =
      sio0->pad_input ? sio0->pad_input(sio0->pad_input_ctx, port) : PadState{};
  pad->state = sample;

  // The first sample after reset only establishes the baseline; an old host
  // toggle must not fire as a fresh Analog press.
  if (!pad->generation_valid) {
    pad->seen_generation = sample.analog_generation;
    pad->generation_valid = true;
    return;
  }
  if (sample.analog_generation == pad->seen_generation) {
    return;
  }
  pad->seen_generation = sample.analog_generation;
  if (pad->config_mode || pad_locked(pad)) {
    return;
  }
  pad->mode = pad->mode == PadMode::Analog ? PadMode::Digital : PadMode::Analog;
  pad_commit_output(sio0, port, pad, pad->output.large, pad->output.small);
}

static void pad_fill_read_reply(Pad* pad) {
  pad->reply_data[0] = (u8)(pad->state.buttons & 0xFF);
  pad->reply_data[1] = (u8)(pad->state.buttons >> 8);
  pad->reply_data[2] = pad->state.right_x;
  pad->reply_data[3] = pad->state.right_y;
  pad->reply_data[4] = pad->state.left_x;
  pad->reply_data[5] = pad->state.left_y;
}

static void pad_prepare_config_reply(Pad* pad) {
  u8 mode_index = pad->mode == PadMode::Analog ? 1 : 0;
  mem_zero(pad->reply_data, (iz)sizeof(pad->reply_data));
  switch (pad->command) {
  case PAD_CMD_READ:
    pad_fill_read_reply(pad);
    break;
  case PAD_CMD_QUERY_MODEL:
    pad->reply_data[0] = 0x01; // PSX analog pad (not DualShock 2)
    pad->reply_data[1] = 0x02; // digital and analog modes
    pad->reply_data[2] = mode_index;
    pad->reply_data[3] = 0x02; // small and large actuators
    pad->reply_data[4] = 0x01; // one actuator combination
    pad->reply_data[5] = 0x00;
    break;
  case PAD_CMD_SET_ACT_ALIGN:
    for (u32 i = 0; i < countof(pad->reply_data); i++) {
      pad->reply_data[i] = pad->actuator_map[i];
      pad->align_pending[i] = 0;
    }
    break;
  default:
    break;
  }
}

static void pad_set_param_reply(Pad* pad, u8 b2, u8 b3, u8 b4, u8 b5) {
  pad->reply_data[0] = 0;
  pad->reply_data[1] = 0;
  pad->reply_data[2] = b2;
  pad->reply_data[3] = b3;
  pad->reply_data[4] = b4;
  pad->reply_data[5] = b5;
}

static void pad_fill_config_param_reply(Pad* pad, u8 param) {
  switch (pad->command) {
  case PAD_CMD_QUERY_ACT:
    if (param == 0x00) {
      pad_set_param_reply(pad, 0x01, 0x02, 0x00, 0x0A); // small motor
    } else if (param == 0x01) {
      pad_set_param_reply(pad, 0x01, 0x01, 0x01, 0x14); // large motor
    } else {
      pad_set_param_reply(pad, 0, 0, 0, 0);
    }
    break;
  case PAD_CMD_QUERY_COMB:
    if (param == 0x00) {
      pad_set_param_reply(pad, 0x02, 0x00, 0x01, 0x00);
    } else {
      pad_set_param_reply(pad, 0, 0, 0, 0);
    }
    break;
  case PAD_CMD_QUERY_MODE:
    // Reply after F3h 5Ah: 00h 00h IdHi IdLo 00h 00h.
    pad_set_param_reply(pad, 0x00,
                        param == 0x00 ? 0x04 : (param == 0x01 ? 0x07 : 0x00),
                        0x00, 0x00);
    break;
  case PAD_CMD_QUERY_MODEL_ALT:
    // Reply after F3h 5Ah: 00h 00h 00h 00h ee 00h.
    pad_set_param_reply(pad, 0x00, 0x00, param <= 0x01 ? 0x01 : 0x00, 0x00);
    break;
  default:
    break;
  }
}

static void pad_send_reply(Pad* pad, u8 next_phase, u8 reply_index) {
  pad->phase = next_phase;
  pad->tx = pad->reply_data[reply_index];
  pad->ack = true;
}

static void pad_config_phase(Sio0* sio0, u32 port, Pad* pad, u8 byte) {
  u8 phase = pad->phase;
  u8 command = pad->command;

  if (phase == PAD_PHASE_FIRST_DATA) {
    switch (command) {
    case PAD_CMD_SET_MAIN_MODE:
      pad->pending_mode = byte;
      break;
    case PAD_CMD_SET_ACT_ALIGN:
      pad->align_pending[0] = byte;
      break;
    case PAD_CMD_READ:
      pad->motor_bytes[0] = byte;
      break;
    case PAD_CMD_CONFIG:
      pad->config_exit_pending = byte == PAD_CONFIG_EXIT;
      break;
    case PAD_CMD_QUERY_ACT:
    case PAD_CMD_QUERY_COMB:
    case PAD_CMD_QUERY_MODE:
    case PAD_CMD_QUERY_MODEL_ALT:
      pad_fill_config_param_reply(pad, byte);
      break;
    default:
      break;
    }
    pad_send_reply(pad, PAD_PHASE_FIRST_DATA + 1, 1);
    return;
  }

  if (phase == PAD_PHASE_FIRST_DATA + 1) {
    switch (command) {
    case PAD_CMD_SET_MAIN_MODE:
      pad->pending_lock = byte;
      pad->reply_data[2] =
          pad->pending_mode <= 0x01 ? 0x00 : SIO0_REPLY_NONE;
      break;
    case PAD_CMD_SET_ACT_ALIGN:
      pad->align_pending[1] = byte;
      break;
    case PAD_CMD_READ:
      pad->motor_bytes[1] = byte;
      break;
    default:
      break;
    }
    pad_send_reply(pad, PAD_PHASE_FIRST_DATA + 2, 2);
    return;
  }

  if (phase < PAD_PHASE_LAST) {
    if (command == PAD_CMD_SET_ACT_ALIGN) {
      pad->align_pending[phase - PAD_PHASE_FIRST_DATA] = byte;
    } else if (command == PAD_CMD_READ) {
      pad->motor_bytes[phase - PAD_PHASE_FIRST_DATA] = byte;
    }
    pad_send_reply(pad, (u8)(phase + 1), (u8)(phase - 2));
    return;
  }

  // Last (9th) byte of every configuration-mode packet.
  if (command == PAD_CMD_SET_ACT_ALIGN) {
    pad->align_pending[5] = byte;
    mem_copy(pad->actuator_map, pad->align_pending,
             (iz)sizeof(pad->actuator_map));
    pad->legacy_rumble = false;
    pad_commit_output(sio0, port, pad, 0, false);
  } else if (command == PAD_CMD_READ) {
    pad->motor_bytes[5] = byte;
    pad_decode_motors(sio0, port, pad, countof(pad->motor_bytes));
  } else if (command == PAD_CMD_SET_MAIN_MODE) {
    if (pad->pending_mode <= 0x01) {
      pad->mode =
          pad->pending_mode == 0x01 ? PadMode::Analog : PadMode::Digital;
      pad->config_lock = pad->pending_lock;
      pad_commit_output(sio0, port, pad, pad->output.large, pad->output.small);
    }
  } else if (command == PAD_CMD_CONFIG) {
    if (pad->config_exit_pending) {
      pad->config_mode = false;
    }
  }
  pad_finish(pad);
}

static void pad_receive(Sio0* sio0, u32 port, Pad* pad, u8 byte) {
  if (pad->phase == PAD_PHASE_IDLE) {
    if (byte != PAD_ADDRESS) {
      pad->tx = SIO0_REPLY_NONE;
      pad->ack = false;
      return;
    }
    pad_latch_host(sio0, port, pad);
    pad->phase = PAD_PHASE_WAIT_COMMAND;
    pad->tx = pad_id(pad);
    pad->ack = true;
    return;
  }

  if (pad->phase == PAD_PHASE_WAIT_COMMAND) {
    pad->config_packet = pad->config_mode;
    pad->config_exit_pending = false;
    mem_zero(pad->motor_bytes, (iz)sizeof(pad->motor_bytes));
    if (pad->config_packet) {
      pad->command = byte;
      pad->phase = PAD_PHASE_WAIT_SECOND;
      pad->tx = PAD_ID_HIGH;
      pad->ack = true;
      return;
    }
    if (byte == PAD_CMD_READ || byte == PAD_CMD_CONFIG) {
      pad->command = byte;
      pad->phase = PAD_PHASE_WAIT_SECOND;
      pad->tx = PAD_ID_HIGH;
      pad->ack = true;
      return;
    }
    pad_finish(pad);
    return;
  }

  if (pad->config_packet) {
    if (pad->phase == PAD_PHASE_WAIT_SECOND) {
      pad_prepare_config_reply(pad);
      pad_send_reply(pad, PAD_PHASE_FIRST_DATA, 0);
      return;
    }
    pad_config_phase(sio0, port, pad, byte);
    return;
  }

  // Normal-mode read (42h) or enter-configuration (43h). Both return the
  // current mode's button/analog reply; 43h consumes its fourth byte as the
  // enter flag and has no motor parameters.
  if (pad->phase == PAD_PHASE_WAIT_SECOND) {
    pad_fill_read_reply(pad);
    pad_send_reply(pad, PAD_PHASE_FIRST_DATA, 0);
    return;
  }

  if (pad->phase == PAD_PHASE_FIRST_DATA) {
    if (pad->command == PAD_CMD_READ) {
      pad->motor_bytes[0] = byte;
    } else if (pad->command == PAD_CMD_CONFIG && byte == PAD_CONFIG_ENTER) {
      pad->config_mode = true;
    }
    pad_send_reply(pad, PAD_PHASE_FIRST_DATA + 1, 1);
    return;
  }

  if (pad->phase == PAD_PHASE_FIRST_DATA + 1) {
    if (pad->command == PAD_CMD_READ) {
      pad->motor_bytes[1] = byte;
    }
    if (pad->mode == PadMode::Analog) {
      pad_send_reply(pad, PAD_PHASE_FIRST_DATA + 2, 2);
      return;
    }
    if (pad->command == PAD_CMD_READ) {
      pad_decode_motors(sio0, port, pad, 2);
    }
    pad_finish(pad);
    return;
  }

  // Analog-mode tail bytes (right X/Y, left X/Y).
  if (pad->phase < PAD_PHASE_LAST) {
    if (pad->command == PAD_CMD_READ) {
      pad->motor_bytes[pad->phase - PAD_PHASE_FIRST_DATA] = byte;
    }
    pad->phase = (u8)(pad->phase + 1);
    pad->tx = pad->reply_data[pad->phase - PAD_PHASE_FIRST_DATA];
    pad->ack = true;
    return;
  }

  if (pad->command == PAD_CMD_READ) {
    pad->motor_bytes[5] = byte;
    pad_decode_motors(sio0, port, pad, countof(pad->motor_bytes));
  }
  pad_finish(pad);
}

static void sio0_begin_packet(Sio0* sio0) {
  sio0->ack = false;
  sio0->active = Sio0Device::None;

  for (u32 i = 0; i < (u32)countof(sio0->port); i++) {
    pad_finish(&sio0->port[i].pad);
    memory_card_reset_protocol(&sio0->port[i].card);
  }
}

// CR.6 resets the console-side SIO0 port and aborts any byte in flight. It does
// not power-cycle the attached controller: configuration mode, analog/digital
// mode, lock, actuator mapping, and rumble state persist across it.
// ps1_docs/sio/serialinterfacessio.md
// ps1_docs/sio/controllersandmemorycards/controllers-configuration-commands.md
static void sio0_port_reset(Sio0* sio0) {
  DCHECK(sio0);
  sio0->mode = 0;
  sio0->control.value = 0;
  sio0->baud = 0;
  sio0->irq = false;
  sio0->ack = false;
  sio0->rx_pending = false;
  sio0->irq_wait_cycles = 0;
  sio0_begin_packet(sio0);
}

void sio0_reset(Sio0* sio0) {
  DCHECK(sio0);
  sio0->mode = 0;
  sio0->control.value = 0;
  sio0->baud = 0;
  sio0->irq = false;
  sio0->ack = false;
  sio0->rx_pending = false;
  sio0->rx = SIO0_REPLY_NONE;
  sio0->irq_wait_cycles = 0;
  sio0->active = Sio0Device::None;

  // Inserted devices and the card image survive a machine reset; controller
  // mode, rumble, and protocol state return to power-on.
  for (u32 i = 0; i < (u32)countof(sio0->port); i++) {
    pad_reset_controller(sio0, i, &sio0->port[i].pad);
    memory_card_reset_protocol(&sio0->port[i].card);
  }
}

u32 sio0_read(Sio0* sio0, u32 offset, u32 width) {
  DCHECK(sio0);

  // Read handlers see the byte address and the real width. Build the 32-bit
  // bus word for the slot and shift the addressed byte into place, matching
  // the CPU's little-endian bus.
  u32 reg = offset & ~3u;
  u32 value = 0;
  switch (reg) {
  case SIO0_OFFSET_DR:
    value = sio0->rx;
    break;
  case SIO0_OFFSET_STAT:
    value = SIO0_STAT_TX_READY | SIO0_STAT_TX_IDLE;
    if (sio0->rx_pending) {
      value |= SIO0_STAT_RX_READY;
    }
    if (sio0->ack) {
      value |= SIO0_STAT_DSR;
    }
    if (sio0->irq) {
      value |= SIO0_STAT_IRQ;
    }
    // The ACK input latch is cleared by reading the status register.
    sio0->ack = false;
    break;
  case SIO0_OFFSET_MODE:
    // MODE at 48h, CTRL at 4Ah, in one bus word.
    value = (u32)sio0->mode | ((u32)sio0->control.value << 16);
    break;
  case SIO0_OFFSET_BAUD_BUS:
    // BAUD at 4Eh occupies the high half of the 4Ch bus word.
    value = (u32)sio0->baud << 16;
    break;
  default:
    return 0;
  }

  u32 shift = (offset & 3u) * 8u;
  u32 result = (value >> shift) & width_mask(width);

  // Reading the first data entry pops it from the receive latch. Wider reads
  // pop one entry; the FIFO-depth approximation is recorded in design.md.
  if (reg == SIO0_OFFSET_DR && (offset & 3u) == 0) {
    sio0->rx_pending = false;
  }
  return result;
}

static void sio0_finish_exchange(Sio0* sio0) {
  if (!sio0->ack) {
    sio0->active = Sio0Device::None;
    return;
  }
  sio0->irq_wait_cycles = SIO0_TRANSFER_CYCLES;
}

// The byte exchange happens in the same service pass: the reply is the
// device's pending byte, and the device advances to its next state.
static void sio0_exchange(Sio0* sio0, u8 byte) {
  u32 port_index = sio0->control.port_select ? 1 : 0;
  Sio0Port* port = &sio0->port[port_index];

  sio0->rx_pending = true;

  if (sio0->active == Sio0Device::None) {
    if (byte == PAD_ADDRESS) {
      sio0->active = Sio0Device::Pad;
    } else if (byte == MEMORY_CARD_ADDRESS) {
      sio0->active = Sio0Device::Card;
    }
  }

  if (sio0->active == Sio0Device::Pad) {
    if (!port->pad.present) {
      sio0->rx = SIO0_REPLY_NONE;
      sio0->active = Sio0Device::None;
      return;
    }
    sio0->rx = port->pad.tx;
    pad_receive(sio0, port_index, &port->pad, byte);
    sio0->ack = port->pad.ack;
    sio0_finish_exchange(sio0);
    return;
  }

  if (sio0->active == Sio0Device::Card) {
    if (!port->card.data) {
      sio0->rx = SIO0_REPLY_NONE;
      sio0->active = Sio0Device::None;
      return;
    }
    sio0->rx = port->card.tx;
    memory_card_receive(&port->card, byte);
    sio0->ack = port->card.ack;
    sio0_finish_exchange(sio0);
    return;
  }

  sio0->rx = SIO0_REPLY_NONE;
}

static void sio0_write_ctrl(Sio0* sio0, u16 value) {
  Sio0ControlBits bits;
  bits.value = value;
  if (bits.reset) {
    sio0_port_reset(sio0);
    return;
  }

  bool acknowledge = bits.ack != 0;
  bits.ack = 0;
  bits.reset = 0;
  sio0->control.value = bits.value;

  // CTRL.4 acknowledges the sticky SIO0 request; I_STAT is acknowledged
  // separately by the interrupt controller.
  if (acknowledge) {
    sio0->irq = false;
  }

  // Releasing /CS ends the packet and resets the addressed devices.
  if (sio0->control.chip_select == 0) {
    sio0_begin_packet(sio0);
  }
}

void sio0_write(Sio0* sio0, u32 offset, u32 value, u32 width) {
  (void)width;
  DCHECK(sio0);

  // On-die MMIO stores arrive as a 32-bit write shifted into the addressed
  // byte lane; recover the source word and dispatch on the exact offset.
  u32 data = value >> ((offset & 3u) * 8u);

  switch (offset) {
  case SIO0_OFFSET_DR:
    // A transfer starts only when TXEN is set.
    if (sio0->control.tx_enable != 0) {
      sio0_exchange(sio0, (u8)data);
    }
    break;
  case SIO0_OFFSET_MODE:
    sio0->mode = (u16)data;
    break;
  case SIO0_OFFSET_CTRL:
    sio0_write_ctrl(sio0, (u16)data);
    break;
  case SIO0_OFFSET_BAUD:
    sio0->baud = (u16)data;
    break;
  default:
    break;
  }
}

bool sio0_step(Sio0* sio0, u32 cycles) {
  DCHECK(sio0);

  // The controller request is raised about 1500 cycles after the byte, so
  // the kernel's stale-IRQ acknowledge (~400 cycles) cannot clear it.
  // ps1_docs/sio/serialinterfacessio.md
  if (sio0->irq_wait_cycles > 0) {
    if (sio0->irq_wait_cycles > cycles) {
      sio0->irq_wait_cycles -= cycles;
    } else {
      sio0->irq_wait_cycles = 0;
      sio0->irq = true;
      sio0->ack = false;
    }
  }

  // The sticky irq latch stays asserted until software acknowledges it;
  // sync_sio_irqs re-latches the machine interrupt level from this return value.
  return sio0->irq;
}

u32 sio0_next_event_cycles(Sio0 const* sio0) {
  DCHECK(sio0);
  return sio0->irq_wait_cycles != 0 ? sio0->irq_wait_cycles
                                    : SIO0_NO_EVENT_CYCLES;
}
