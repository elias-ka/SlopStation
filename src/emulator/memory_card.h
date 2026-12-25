#pragma once

#include "base.h"

// One frame is 128 bytes; the card holds 16 blocks of 64 frames.
// ps1_docs/sio/controllersandmemorycards/memory-card-data-format.md
inline constexpr u32 MEMORY_CARD_SECTOR_SIZE = 0x80;
inline constexpr u32 MEMORY_CARD_SECTORS = 0x400;
inline constexpr u32 MEMORY_CARD_SIZE =
    MEMORY_CARD_SECTOR_SIZE * MEMORY_CARD_SECTORS;

// Address byte for a memory card on a controller port.
// ps1_docs/sio/controllersandmemorycards/controller-and-memory-card-overview.md
inline constexpr u8 MEMORY_CARD_ADDRESS = 0x81;

struct MemoryCard {
  u8* data;   // MEMORY_CARD_SIZE bytes owned by the machine's arena
  u8 flag;    // directory state reported by every command
  u8 command; // 'R', 'W', or 'S'
  u8 phase;
  u16 address; // sector number
  u16 index;   // byte within the sector or ID reply index
  u8 checksum;
  u8 end; // write result byte: 47h, 4Eh, or FFh
  u8 buffer[MEMORY_CARD_SECTOR_SIZE];
  u8 tx;    // byte driven during the next transfer
  bool ack; // device requests another byte after the current one
};

// Writes the canonical empty-card directory: header, 15 free frames,
// broken-sector list, unused frames, and the write-test frame.
void memory_card_format(u8* data);

// Clears packet state only; the image and flag survive a machine reset.
void memory_card_reset_protocol(MemoryCard* card);

// Handles one received byte and prepares `tx`/`ack` for the next transfer.
// Returns false only when an idle port receives a non-matching address byte.
// ps1_docs/sio/controllersandmemorycards/memory-card-read-write-commands.md
bool memory_card_receive(MemoryCard* card, u8 byte);

// XOR of a directory frame's first 127 bytes.
u8 memory_card_frame_checksum(u8 const* frame);
