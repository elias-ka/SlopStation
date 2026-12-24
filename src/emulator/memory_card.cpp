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
  CARD_HEADER_MAGIC_M = 'M',
  CARD_HEADER_MAGIC_C = 'C',
  CARD_REPLY_ID1 = 0x5A,
  CARD_REPLY_ID2 = 0x5D,
  CARD_REPLY_ACK1 = 0x5C,
  CARD_REPLY_ACK2 = 0x5D,
  CARD_REPLY_NONE = 0xFF,
  CARD_END_GOOD = 0x47,
  CARD_END_BAD_CHECKSUM = 0x4E,
  CARD_END_BAD_SECTOR = 0xFF,
  CARD_FLAG_DIRECTORY_UNREAD = 0x08,
  CARD_DIRECTORY_FREE = 0xA0,
  CARD_DIRECTORY_UNUSED = 0xFF,
  CARD_DIRECTORY_SECTORS = 16,
  CARD_BROKEN_SECTORS_START = 16,
  CARD_REPLACEMENT_SECTORS_START = 36,
  CARD_WRITE_TEST_SECTOR = 63,
};

constexpr u8 CARD_ID_REPLIES[] = {CARD_REPLY_ID1,
                                  CARD_REPLY_ID2,
                                  CARD_REPLY_ACK1,
                                  CARD_REPLY_ACK2,
                                  0x04,
                                  0x00,
                                  0x00,
                                  0x80};

static u8* card_sector(u8* data, u32 address) {
  return data + (iz)address * MEMORY_CARD_SECTOR_SIZE;
}

static void card_reply(MemoryCard* card, u8 value) {
  card->tx = value;
  card->ack = true;
}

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
  u8* header = card_sector(data, 0);
  header[0] = CARD_HEADER_MAGIC_M;
  header[1] = CARD_HEADER_MAGIC_C;
  header[MEMORY_CARD_SECTOR_SIZE - 1] = memory_card_frame_checksum(header);

  // Directory frames 1..15: free, state A0h.
  for (u32 i = 1; i < CARD_DIRECTORY_SECTORS; i++) {
    u8* frame = card_sector(data, i);
    frame[0] = CARD_DIRECTORY_FREE;
    frame[MEMORY_CARD_SECTOR_SIZE - 1] = memory_card_frame_checksum(frame);
  }

  // Broken sector list: no broken sectors.
  for (u32 i = CARD_BROKEN_SECTORS_START; i < CARD_REPLACEMENT_SECTORS_START;
       i++) {
    u8* frame = card_sector(data, i);
    frame[0] = CARD_DIRECTORY_UNUSED;
    frame[1] = CARD_DIRECTORY_UNUSED;
    frame[2] = CARD_DIRECTORY_UNUSED;
    frame[3] = CARD_DIRECTORY_UNUSED;
    frame[MEMORY_CARD_SECTOR_SIZE - 1] = memory_card_frame_checksum(frame);
  }

  // Replacement data, unused frames, and the write-test frame.
  for (u32 i = CARD_REPLACEMENT_SECTORS_START; i < CARD_WRITE_TEST_SECTOR;
       i++) {
    mem_set(card_sector(data, i), CARD_DIRECTORY_UNUSED,
            MEMORY_CARD_SECTOR_SIZE);
  }
  mem_copy(card_sector(data, CARD_WRITE_TEST_SECTOR), header,
           MEMORY_CARD_SECTOR_SIZE);
}

void memory_card_reset_protocol(MemoryCard* card) {
  DCHECK(card);
  card->command = 0;
  card->phase = CARD_PHASE_IDLE;
  card->address = 0;
  card->index = 0;
  card->checksum = 0;
  card->tx = CARD_REPLY_NONE;
  card->ack = false;
}

static void card_abort(MemoryCard* card) {
  card->phase = CARD_PHASE_IDLE;
  card->tx = CARD_REPLY_NONE;
  card->ack = false;
}

static u8 card_read_checksum(MemoryCard const* card) {
  u8 const* sector = card_sector(card->data, card->address);
  u8 sum = (u8)((card->address >> 8) ^ (u8)card->address);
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
      card->tx = CARD_REPLY_NONE;
      card->ack = false;
      return false;
    }
    card->phase = CARD_PHASE_COMMAND;
    card_reply(card, card->flag);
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
    card_reply(card, CARD_REPLY_ID1);
    return true;

  case CARD_PHASE_READ_ID1:
    card->phase = CARD_PHASE_READ_ID2;
    card_reply(card, CARD_REPLY_ID2);
    break;

  case CARD_PHASE_READ_ID2:
    card->phase = CARD_PHASE_READ_ADDR_MSB;
    card_reply(card, 0x00);
    break;

  case CARD_PHASE_READ_ADDR_MSB:
    card->address = (u16)((u16)byte << 8);
    card->phase = CARD_PHASE_READ_ADDR_LSB;
    card_reply(card, byte); // the reply to LSB is the MSB just sent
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
    card_reply(card, CARD_REPLY_ACK1);
    break;

  case CARD_PHASE_READ_ACK1:
    card->phase = CARD_PHASE_READ_ACK2;
    card_reply(card, CARD_REPLY_ACK2);
    break;

  case CARD_PHASE_READ_ACK2:
    card->phase = CARD_PHASE_READ_CONFIRM_MSB;
    card_reply(card, (u8)(card->address >> 8));
    break;

  case CARD_PHASE_READ_CONFIRM_MSB:
    card->phase = CARD_PHASE_READ_CONFIRM_LSB;
    card_reply(card, (u8)card->address);
    break;

  case CARD_PHASE_READ_CONFIRM_LSB:
    if (card->address >= MEMORY_CARD_SECTORS) {
      card_abort(card);
      return true;
    }
    card->index = 0;
    card->phase = CARD_PHASE_READ_DATA;
    card_reply(card, card_sector(card->data, card->address)[0]);
    break;

  case CARD_PHASE_READ_DATA: {
    card->index++;
    if (card->index < MEMORY_CARD_SECTOR_SIZE) {
      card_reply(card, card_sector(card->data, card->address)[card->index]);
    } else {
      card->phase = CARD_PHASE_READ_CHECKSUM;
      card_reply(card, card->checksum);
    }
    break;
  }

  case CARD_PHASE_READ_CHECKSUM:
    // Prepare the end byte; the following transfer clocks it out and the
    // card releases /ACK afterwards.
    card->phase = CARD_PHASE_IDLE;
    card_reply(card, CARD_END_GOOD);
    break;

  case CARD_PHASE_WRITE_ID1:
    card->phase = CARD_PHASE_WRITE_ID2;
    card_reply(card, CARD_REPLY_ID2);
    break;

  case CARD_PHASE_WRITE_ID2:
    card->phase = CARD_PHASE_WRITE_ADDR_MSB;
    card_reply(card, 0x00);
    break;

  case CARD_PHASE_WRITE_ADDR_MSB:
    card->address = (u16)((u16)byte << 8);
    card->phase = CARD_PHASE_WRITE_ADDR_LSB;
    card_reply(card, byte);
    break;

  case CARD_PHASE_WRITE_ADDR_LSB:
    card->address = (u16)(card->address | byte);
    card->index = 0;
    card->checksum = (u8)(card->address >> 8) ^ (u8)card->address;
    card->phase = CARD_PHASE_WRITE_DATA;
    card_reply(card, 0x00);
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
    card_reply(card, 0x00);
    break;

  case CARD_PHASE_WRITE_CHECKSUM: {
    bool valid_sector = card->address < MEMORY_CARD_SECTORS;
    if (valid_sector && byte == card->checksum) {
      mem_copy(card_sector(card->data, card->address), card->buffer,
               MEMORY_CARD_SECTOR_SIZE);
      card->flag &= (u8)~CARD_FLAG_DIRECTORY_UNREAD;
      card->end = CARD_END_GOOD;
    } else if (!valid_sector) {
      card->end = CARD_END_BAD_SECTOR;
    } else {
      card->end = CARD_END_BAD_CHECKSUM;
    }
    card->phase = CARD_PHASE_WRITE_ACK1;
    card_reply(card, CARD_REPLY_ACK1);
    break;
  }

  case CARD_PHASE_WRITE_ACK1:
    card->phase = CARD_PHASE_WRITE_ACK2;
    card_reply(card, CARD_REPLY_ACK2);
    break;

  case CARD_PHASE_WRITE_ACK2:
    // Prepare the end byte; the following transfer clocks it out and the
    // card releases /ACK afterwards.
    card->phase = CARD_PHASE_IDLE;
    card_reply(card, card->end);
    break;

  case CARD_PHASE_ID:
    if (card->index < (u16)countof(CARD_ID_REPLIES)) {
      card_reply(card, CARD_ID_REPLIES[card->index]);
      card->index++;
      if (card->index >= countof(CARD_ID_REPLIES)) {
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
