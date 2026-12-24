#include "sio1.h"

// SIO1 is hardwired to asynchronous mode and has no peer in the emulated
// console. The transmitter therefore reports ready, the receiver never fills,
// and the only interrupt the port can raise is the documented TX-ready
// condition. ps1_docs/sio/serialinterfacessio.md

static u16 status_value(Sio1 const* sio1) {
  // TXRDY and TXU are set because the (nonexistent) byte leaves in the write
  // pass. CTS is reported on so TX is permitted; the pin state is not
  // observable without a remote device.
  u32 value = SIO1_SR_TX_READY | SIO1_SR_TX_IDLE | SIO1_SR_CTS;
  if (sio1->irq) {
    value |= SIO1_SR_IRQ;
  }
  return (u16)value;
}

// CR bit 6 resets the port: MR, CR and BR read back as zero and the interrupt
// flag clears, but the internal register at 1F80105Ch keeps its value.
static void sio1_port_reset(Sio1* sio1) {
  sio1->mode = 0;
  sio1->control.value = 0;
  sio1->baud = 0;
  sio1->irq = false;
}

void sio1_reset(Sio1* sio1) {
  DCHECK(sio1);
  sio1_port_reset(sio1);
  sio1->internal = 0;
}

u32 sio1_read(Sio1* sio1, u32 offset, u32 width) {
  DCHECK(sio1);
  if (width == 0) {
    return 0;
  }

  // Read handlers see the byte address and the real width. Build the 32-bit
  // bus word for the slot and shift the addressed byte into place.
  u32 reg = offset & ~3u;
  u32 value = 0;
  switch (reg) {
  case SIO1_OFFSET_DR:
    // The receive FIFO is always empty because no peer can send.
    break;
  case SIO1_OFFSET_SR:
    value = status_value(sio1);
    break;
  case SIO1_OFFSET_MR:
    // MR at 58h and CR at 5Ah, in one bus word.
    value = (u32)sio1->mode | ((u32)sio1->control.value << 16);
    break;
  case SIO1_OFFSET_INTERNAL:
    // The internal register at 5Ch and BR at 5Eh.
    value = (u32)sio1->internal | ((u32)sio1->baud << 16);
    break;
  default:
    return 0;
  }

  u32 shift = (offset & 3u) * 8u;
  return (value >> shift) & width_mask(width);
}

// CR controls TX enable, the two reset bits (which read back as zero), and the
// TX interrupt enables. Enabling TXIEN while the transmitter is ready is the
// documented ready condition.
static void sio1_write_control(Sio1* sio1, u16 value) {
  bool const tx_irq_was_enabled = sio1->control.tx_irq_enable != 0;
  Sio1ControlBits written;
  written.value = value;
  Sio1ControlBits stored = written;
  stored.error_reset = 0;
  stored.intr_reset = 0;
  sio1->control.value = stored.value;
  if (written.error_reset != 0 || written.intr_reset != 0) {
    sio1->irq = false;
  }
  if (written.intr_reset != 0) {
    sio1_port_reset(sio1);
  } else if (sio1->control.tx_irq_enable != 0 && !tx_irq_was_enabled) {
    sio1->irq = true;
  }
}

void sio1_write(Sio1* sio1, u32 offset, u32 value, u32 width) {
  (void)width;
  DCHECK(sio1);

  // On-die MMIO stores arrive as a 32-bit write shifted into the addressed
  // byte lane, so recover the source word and dispatch on the exact offset.
  u32 shift = (offset & 3u) * 8u;
  u32 data = shift ? value >> shift : value;

  switch (offset) {
  case SIO1_OFFSET_DR:
    // A byte written with TXEN set is sent immediately. Nothing consumes
    // it, so the transmitter is ready again in the same pass; TXIEN then
    // raises the documented ready request.
    if (sio1->control.tx_enable != 0 && sio1->control.tx_irq_enable != 0) {
      sio1->irq = true;
    }
    break;
  case SIO1_OFFSET_MR:
    sio1->mode = (u16)data;
    break;
  case SIO1_OFFSET_CR:
    sio1_write_control(sio1, (u16)data);
    break;
  case SIO1_OFFSET_INTERNAL:
    sio1->internal = (u16)data;
    break;
  case SIO1_OFFSET_BR:
    sio1->baud = (u16)data;
    break;
  default:
    break;
  }
}

bool sio1_step(Sio1* sio1, u32 cycles) {
  DCHECK(sio1);
  (void)cycles;
  return sio1->irq;
}
