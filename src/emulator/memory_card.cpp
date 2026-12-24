#include "memory_card.h"

// ps1_docs/sio/controllersandmemorycards/memory-card-read-write-commands.md
// ps1_docs/sio/controllersandmemorycards/memory-card-data-format.md
enum : u8 {
  CARD_PHASE_IDLE = 0,
  CARD_PHASE_COMMAND,

  CARD_PHASE_READ_ID1,
  CARD_PHASE_READ_ID2,
  CARD_PHASE_READ_ADDR_MSB,
  CARD_PHASE_READ_ADDR_LSB,
  CARD_PHASE_READ_ACK1,
  CARD_PHASE_READ_ACK2,
  CARD_PHASE_READ_CONFIRM_MSB,
  CARD_PHASE_READ_CONFIRM_LSB,
  CARD_PHASE_READ_DATA,
  CARD_PHASE_READ_CHECKSUM,
  CARD_PHASE_READ_END,

  CARD_PHASE_WRITE_ID1,
  CARD_PHASE_WRITE_ID2,
  CARD_PHASE_WRITE_ADDR_MSB,
  CARD_PHASE_WRITE_ADDR_LSB,
  CARD_PHASE_WRITE_DATA,
  CARD_PHASE_WRITE_CHECKSUM,
  CARD_PHASE_WRITE_ACK1,
  CARD_PHASE_WRITE_ACK2,
  CARD_PHASE_WRITE_END,

  CARD_PHASE_ID,
};

enum : u8 {
  CARD_COMMAND_READ = 'R',
  CARD_COMMAND_WRITE = 'W',
  CARD_COMMAND_ID = 'S',
  CARD_END_GOOD = 0x47,
  CARD_END_BAD_CHECKSUM = 0x4E,
  CARD_END_BAD_SECTOR = 0xFF,
  CARD_FLAG_DIRECTORY_UNREAD = 0x08,
};

static u8 const CARD_ID_REPLIES[8] = {0x5A, 0x5D, 0x5C, 0x5D,
                                      0x04, 0x00, 0x00, 0x80};

u8 memory_card_frame_checksum(u8 const* frame) {
  CHECK(frame);
  u8 sum = 0;
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE - 1; i++) {
    sum ^= frame[i];
  }
  return sum;
}

void memory_card_format(u8* data) {
  CHECK(data);
  mem_zero(data, MEMORY_CARD_SIZE);

  // Header frame: "MC", zero fill, checksum (0Eh on an empty card).
  u8* header = data;
  header[0] = 'M';
  header[1] = 'C';
  header[MEMORY_CARD_SECTOR_SIZE - 1] = memory_card_frame_checksum(header);

  // Directory frames 1..15: free, state A0h.
  for (u32 i = 1; i < 16; i++) {
    u8* frame = data + i * MEMORY_CARD_SECTOR_SIZE;
    frame[0] = 0xA0;
    frame[MEMORY_CARD_SECTOR_SIZE - 1] = memory_card_frame_checksum(frame);
  }

  // Broken sector list: no broken sectors.
  for (u32 i = 16; i < 36; i++) {
    u8* frame = data + i * MEMORY_CARD_SECTOR_SIZE;
    frame[0] = 0xFF;
    frame[1] = 0xFF;
    frame[2] = 0xFF;
    frame[3] = 0xFF;
    frame[MEMORY_CARD_SECTOR_SIZE - 1] = memory_card_frame_checksum(frame);
  }

  // Replacement data, unused frames, and the write-test frame.
  for (u32 i = 36; i < 63; i++) {
    mem_set(data + i * MEMORY_CARD_SECTOR_SIZE, 0xFF, MEMORY_CARD_SECTOR_SIZE);
  }
  mem_copy(data + 63 * MEMORY_CARD_SECTOR_SIZE, header,
           MEMORY_CARD_SECTOR_SIZE);
}

void memory_card_reset_protocol(MemoryCard* card) {
  DCHECK(card);
  card->command = 0;
  card->phase = CARD_PHASE_IDLE;
  card->address = 0;
  card->index = 0;
  card->checksum = 0;
  card->tx = 0xFF;
  card->ack = false;
}

static void card_abort(MemoryCard* card) {
  card->phase = CARD_PHASE_IDLE;
  card->tx = 0xFF;
  card->ack = false;
}

static u8 card_read_checksum(MemoryCard const* card) {
  u8 const* sector = card->data + (iz)card->address * MEMORY_CARD_SECTOR_SIZE;
  u8 sum = (u8)(card->address >> 8) ^ (u8)card->address;
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    sum ^= sector[i];
  }
  return sum;
}

bool memory_card_receive(MemoryCard* card, u8 byte) {
  DCHECK(card);

  switch (card->phase) {
  case CARD_PHASE_IDLE:
    if (byte != MEMORY_CARD_ADDRESS) {
      card->tx = 0xFF;
      card->ack = false;
      return false;
    }
    card->phase = CARD_PHASE_COMMAND;
    card->tx = card->flag;
    card->ack = true;
    return true;

  case CARD_PHASE_COMMAND:
    card->command = byte;
    switch (byte) {
    case CARD_COMMAND_READ:
      card->phase = CARD_PHASE_READ_ID1;
      break;
    case CARD_COMMAND_WRITE:
      card->phase = CARD_PHASE_WRITE_ID1;
      card->index = 0;
      card->checksum = 0;
      break;
    case CARD_COMMAND_ID:
      card->phase = CARD_PHASE_ID;
      card->index = 1; // 5Ah is already loaded as the next reply
      break;
    default:
      // An unsupported command replies with the flag byte and then ends
      // the packet; the transfer clocking it out gets no /ACK.
      card->tx = card->flag;
      card->ack = false;
      card->phase = CARD_PHASE_IDLE;
      return true;
    }
    card->tx = 0x5A;
    card->ack = true;
    return true;

  case CARD_PHASE_READ_ID1:
    card->phase = CARD_PHASE_READ_ID2;
    card->tx = 0x5D;
    card->ack = true;
    break;

  case CARD_PHASE_READ_ID2:
    card->phase = CARD_PHASE_READ_ADDR_MSB;
    card->tx = 0x00;
    card->ack = true;
    break;

  case CARD_PHASE_READ_ADDR_MSB:
    card->address = (u16)((u16)byte << 8);
    card->phase = CARD_PHASE_READ_ADDR_LSB;
    card->tx = byte; // the reply to LSB is the MSB just sent
    card->ack = true;
    break;

  case CARD_PHASE_READ_ADDR_LSB:
    card->address = (u16)(card->address | byte);
    if (card->address >= MEMORY_CARD_SECTORS) {
      // Sony cards answer FFFFh and then stop; no data follows.
      card->address = 0xFFFF;
      card->checksum = 0;
    } else {
      card->checksum = card_read_checksum(card);
    }
    card->phase = CARD_PHASE_READ_ACK1;
    card->tx = 0x5C;
    card->ack = true;
    break;

  case CARD_PHASE_READ_ACK1:
    card->phase = CARD_PHASE_READ_ACK2;
    card->tx = 0x5D;
    card->ack = true;
    break;

  case CARD_PHASE_READ_ACK2:
    card->phase = CARD_PHASE_READ_CONFIRM_MSB;
    card->tx = (u8)(card->address >> 8);
    card->ack = true;
    break;

  case CARD_PHASE_READ_CONFIRM_MSB:
    card->phase = CARD_PHASE_READ_CONFIRM_LSB;
    card->tx = (u8)card->address;
    card->ack = true;
    break;

  case CARD_PHASE_READ_CONFIRM_LSB:
    if (card->address >= MEMORY_CARD_SECTORS) {
      card_abort(card);
      return true;
    }
    card->index = 0;
    card->phase = CARD_PHASE_READ_DATA;
    card->tx = card->data[card->address * MEMORY_CARD_SECTOR_SIZE];
    card->ack = true;
    break;

  case CARD_PHASE_READ_DATA: {
    card->index++;
    if (card->index < MEMORY_CARD_SECTOR_SIZE) {
      card->tx =
          card->data[card->address * MEMORY_CARD_SECTOR_SIZE + card->index];
    } else {
      card->phase = CARD_PHASE_READ_CHECKSUM;
      card->tx = card->checksum;
    }
    card->ack = true;
    break;
  }

  case CARD_PHASE_READ_CHECKSUM:
    // Prepare the end byte; the following transfer clocks it out and the
    // card releases /ACK afterwards.
    card->tx = CARD_END_GOOD;
    card->ack = true;
    card->phase = CARD_PHASE_IDLE;
    break;

  case CARD_PHASE_WRITE_ID1:
    card->phase = CARD_PHASE_WRITE_ID2;
    card->tx = 0x5D;
    card->ack = true;
    break;

  case CARD_PHASE_WRITE_ID2:
    card->phase = CARD_PHASE_WRITE_ADDR_MSB;
    card->tx = 0x00;
    card->ack = true;
    break;

  case CARD_PHASE_WRITE_ADDR_MSB:
    card->address = (u16)((u16)byte << 8);
    card->phase = CARD_PHASE_WRITE_ADDR_LSB;
    card->tx = byte;
    card->ack = true;
    break;

  case CARD_PHASE_WRITE_ADDR_LSB:
    card->address = (u16)(card->address | byte);
    card->index = 0;
    card->checksum = (u8)(card->address >> 8) ^ (u8)card->address;
    card->phase = CARD_PHASE_WRITE_DATA;
    card->tx = 0x00;
    card->ack = true;
    break;

  case CARD_PHASE_WRITE_DATA:
    // Stage the sector in the packet state so a bad checksum does not
    // modify the card image.
    card->buffer[card->index] = byte;
    card->checksum ^= byte;
    card->index++;
    if (card->index >= MEMORY_CARD_SECTOR_SIZE) {
      card->phase = CARD_PHASE_WRITE_CHECKSUM;
    }
    card->tx = 0x00;
    card->ack = true;
    break;

  case CARD_PHASE_WRITE_CHECKSUM: {
    bool valid_sector = card->address < MEMORY_CARD_SECTORS;
    if (valid_sector && byte == card->checksum) {
      mem_copy(card->data + (iz)card->address * MEMORY_CARD_SECTOR_SIZE,
               card->buffer, MEMORY_CARD_SECTOR_SIZE);
      card->flag &= (u8)~CARD_FLAG_DIRECTORY_UNREAD;
      card->end = CARD_END_GOOD;
    } else if (!valid_sector) {
      card->end = CARD_END_BAD_SECTOR;
    } else {
      card->end = CARD_END_BAD_CHECKSUM;
    }
    card->phase = CARD_PHASE_WRITE_ACK1;
    card->tx = 0x5C;
    card->ack = true;
    break;
  }

  case CARD_PHASE_WRITE_ACK1:
    card->phase = CARD_PHASE_WRITE_ACK2;
    card->tx = 0x5D;
    card->ack = true;
    break;

  case CARD_PHASE_WRITE_ACK2:
    // Prepare the end byte; the following transfer clocks it out and the
    // card releases /ACK afterwards.
    card->tx = card->end;
    card->ack = true;
    card->phase = CARD_PHASE_IDLE;
    break;

  case CARD_PHASE_ID:
    if (card->index < 8) {
      card->tx = CARD_ID_REPLIES[card->index];
      card->ack = true;
      card->index++;
      if (card->index >= 8) {
        card->phase = CARD_PHASE_IDLE;
      }
    } else {
      card_abort(card);
    }
    break;

  default:
    card_abort(card);
    break;
  }
  return true;
}
