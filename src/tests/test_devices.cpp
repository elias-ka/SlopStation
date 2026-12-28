#include "agent_protocol.h"
#include "base.h"
#include "debug_server.h"
#include "machine.h"
#include "mips_constants.h"
#include "mips_disasm.h"
#include "rsp.h"
#include "test_support.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

inline constexpr u32 DEBUG_SERVER_REGISTER_COUNT = 104;

void test_file_map() {
  char const* path = "slopstation_file_map_test.tmp";
  u8 const content[5] = {1, 2, 3, 4, 5};
  std::FILE* file = std::fopen(path, "wb");
  check(file != nullptr, "file_map temp create");
  check(std::fwrite(content, 1, sizeof(content), file) == sizeof(content),
        "file_map temp write");
  std::fclose(file);

  FileMap map{};
  check(file_map(str_from_cstr(path), &map), "file_map maps");
  check(map.size == sizeof(content), "file_map size");
  check(std::memcmp(map.data, content, sizeof(content)) == 0,
        "file_map contents");
  file_unmap(&map);
  check(map.data == nullptr && map.size == 0, "file_unmap clears");
  check(std::remove(path) == 0, "file_map temp remove");
  check(!file_map("slopstation_missing_file.tmp", &map),
        "file_map rejects missing");
}

void test_sio0_registers() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});

  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_MODE, 0x000D);
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_MODE) == 0x000D,
        "sio0 mode round trip");

  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x1003);
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL) == 0x1003,
        "sio0 ctrl round trip");

  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_BAUD, 0x0088);
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_BAUD) == 0x0088,
        "sio0 baud round trip");

  // A byte store to DR is one data byte and starts a transfer.
  bus_write8(&machine->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x42);
  check(machine->sio0.rx_pending, "sio0 byte starts a transfer");
  check(machine->sio0.rx == 0xFF, "sio0 byte reaches the engine");
  check((bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_STAT) &
         SIO0_STAT_TX_READY) != 0,
        "sio0 reports tx ready");

  // CTRL.6 restores the power-on register values and aborts the transfer.
  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0040);
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_MODE) == 0,
        "sio0 mode reset");
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL) == 0,
        "sio0 ctrl reset");
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_BAUD) == 0,
        "sio0 baud reset");
  check(!machine->sio0.rx_pending, "sio0 reset aborts the transfer");

  // A DR write without TXEN must not start an exchange.
  bus_write8(&machine->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x01);
  check(!machine->sio0.rx_pending, "sio0 needs txen to transfer");
  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0001);
  bus_write8(&machine->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x01);
  check(machine->sio0.rx_pending && machine->sio0.rx == 0xFF,
        "sio0 transfers with txen");

  // The controller request follows the transfer window, not the byte.
  check(!machine->sio0.irq, "sio0 request is deferred");
  sio0_step(&machine->sio0, 1000);
  check(!machine->sio0.irq, "sio0 request waits for the window");
  sio0_step(&machine->sio0, 600);
  check(machine->sio0.irq, "sio0 request arrives after the window");
  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0010);
  check(!machine->sio0.irq, "ctrl.4 clears the sio0 request");

  // Port 2 is independently populated: an empty slot times out, a card
  // answers its address byte.
  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x2001);
  machine->sio0.port[1].card.data = nullptr;
  bus_write8(&machine->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x81);
  check(!machine->sio0.ack && machine->sio0.rx == 0xFF,
        "empty port 2 times out");
  machine->sio0.port[1].card.data = machine->sio0.port[0].card.data;
  machine->sio0.port[1].card.flag = 0x08;
  bus_write8(&machine->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x81);
  check(machine->sio0.ack, "port 2 card acknowledges its address");

  arena_destroy(arena);
}

void test_sio0_port_reset_preserves_pad() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  Sio0* sio0 = &machine->sio0;
  Pad* pad = &sio0->port[0].pad;

  // Enter configuration mode with 01 43 00 01 00, as games do when probing
  // CTP2.0 controllers.
  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0001);
  u8 const enter_config[] = {0x01, 0x43, 0x00, 0x01, 0x00};
  for (u8 byte : enter_config) {
    bus_write8(&machine->bus, SIO0_BASE + SIO0_OFFSET_DR, byte);
  }
  check(pad->config_mode, "pad enters configuration mode");
  pad->mode = PadMode::Analog;
  pad->config_lock = 3;
  pad->legacy_rumble = false;
  pad->actuator_map[0] = 0x00;
  PadOutput const before = pad->output;

  // CTRL.6 resets the port registers and aborts the transfer, but the
  // attached controller remains in configuration/analog mode.
  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0040);
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL) == 0,
        "port reset clears ctrl");
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_MODE) == 0,
        "port reset clears mode");
  check(bus_read16(&machine->bus, SIO0_BASE + SIO0_OFFSET_BAUD) == 0,
        "port reset clears baud");
  check(!sio0->rx_pending, "port reset aborts the transfer");
  check(pad->config_mode, "port reset preserves pad config mode");
  check(pad->mode == PadMode::Analog, "port reset preserves pad analog mode");
  check(pad->config_lock == 3, "port reset preserves pad mode lock");
  check(!pad->legacy_rumble && pad->actuator_map[0] == 0x00,
        "port reset preserves actuator mapping");
  check(pad->output.analog == before.analog &&
            pad->output.mode_locked == before.mode_locked,
        "port reset preserves published pad state");

  // The next address byte still identifies the pad as being in config mode.
  bus_write16(&machine->bus, SIO0_BASE + SIO0_OFFSET_CTRL, 0x0001);
  bus_write8(&machine->bus, SIO0_BASE + SIO0_OFFSET_DR, 0x01);
  check(pad->tx == 0xF3, "pad keeps config-mode id after port reset");

  arena_destroy(arena);
}

void test_memory_card_image() {
  char path[512];
  char const* temp = std::getenv("TEMP");
  iz len = std::snprintf(path, sizeof(path),
                         "%s/slopstation_card_image_test.mcd",
                         temp ? temp : ".");
  check(len > 0 && len < (iz)sizeof(path), "card image path fits");
  std::remove(path);

  Arena* arena = arena_create(64 << 20);
  MachineConfig config{
      .card_path = {str_from_cstr(path)},
  };
  Machine* first = machine_create(arena, config);
  u8* card = first->sio0.port[0].card.data;
  check(card != nullptr, "card port 1 is populated");
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    card[5 * MEMORY_CARD_SECTOR_SIZE + i] = (u8)(i ^ 0x5Au);
  }
  machine_save_cards(first);
  bool saved = file_exists(config.card_path[0]);

  Arena* arena2 = arena_create(64 << 20);
  Machine* second = machine_create(arena2, config);
  u8* loaded = second->sio0.port[0].card.data;
  u8 loaded_byte =
      loaded ? loaded[5 * MEMORY_CARD_SECTOR_SIZE] : (u8)0xFFu;
  bool removed = std::remove(path) == 0;
  check(saved, "card image is written");
  check(loaded_byte == 0x5Au, "card image is loaded");
  check(removed, "card image removed");
  arena_destroy(arena2);
  arena_destroy(arena);
}

void test_memory_card_format() {
  Arena* arena = arena_create(1 << 20);
  u8* data = push_array(arena, u8, MEMORY_CARD_SIZE);
  memory_card_format(data);

  check(data[0] == 'M' && data[1] == 'C', "card header");
  check(data[MEMORY_CARD_SECTOR_SIZE - 1] == 0x0E, "empty card checksum");
  check(data[MEMORY_CARD_SECTOR_SIZE - 1] == memory_card_frame_checksum(data),
        "header checksum");

  for (u32 i = 1; i < 16; i++) {
    u8* frame = data + (iz)i * MEMORY_CARD_SECTOR_SIZE;
    check(frame[0] == 0xA0, "free directory state");
    check(frame[MEMORY_CARD_SECTOR_SIZE - 1] ==
              memory_card_frame_checksum(frame),
          "directory checksum");
  }
  for (u32 i = 16; i < 36; i++) {
    u8* frame = data + (iz)i * MEMORY_CARD_SECTOR_SIZE;
    check(frame[0] == 0xFF && frame[3] == 0xFF, "empty broken-sector entry");
    check(frame[MEMORY_CARD_SECTOR_SIZE - 1] ==
              memory_card_frame_checksum(frame),
          "broken-sector checksum");
  }

  arena_destroy(arena);
}

static void card_write_packet(MemoryCard* card, u16 address, u8 const* data,
                              u8 checksum) {
  memory_card_receive(card, MEMORY_CARD_ADDRESS);
  memory_card_receive(card, 'W');
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  memory_card_receive(card, (u8)(address >> 8));
  memory_card_receive(card, (u8)address);
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    memory_card_receive(card, data[i]);
  }
  memory_card_receive(card, checksum);
}

static void card_read_packet(MemoryCard* card, u16 address, u8* out) {
  memory_card_receive(card, MEMORY_CARD_ADDRESS);
  memory_card_receive(card, 'R');
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  memory_card_receive(card, (u8)(address >> 8));
  memory_card_receive(card, (u8)address);
  // Acknowledge 1, acknowledge 2, confirmed address MSB/LSB.
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  memory_card_receive(card, 0x00);
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    out[i] = card->tx;
    memory_card_receive(card, 0x00);
  }
  check(card->tx == card->checksum, "read checksum");
  memory_card_receive(card, 0x00);
  check(card->tx == 0x47, "read end byte");
  memory_card_receive(card, 0x00);
  check(!card->ack, "read ends without ack");
}

void test_memory_card_protocol() {
  Arena* arena = arena_create(1 << 20);
  MemoryCard card{};
  card.data = push_array(arena, u8, MEMORY_CARD_SIZE);
  card.flag = 0x08;
  memory_card_format(card.data);
  memory_card_reset_protocol(&card);

  // Address selection reports the flag and requests the command byte.
  check(memory_card_receive(&card, MEMORY_CARD_ADDRESS), "card address");
  check(card.tx == 0x08, "flag before write");
  check(card.ack, "card acks the address");

  // Get ID.
  memory_card_receive(&card, 'S');
  u8 const id_replies[8] = {0x5A, 0x5D, 0x5C, 0x5D, 0x04, 0x00, 0x00, 0x80};
  for (u32 i = 0; i < 8; i++) {
    check(card.tx == id_replies[i], "id reply");
    memory_card_receive(&card, 0x00);
  }
  check(!card.ack, "id ends without ack");

  // Write sector 1 and verify the image changed.
  u8 sector[MEMORY_CARD_SECTOR_SIZE];
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    sector[i] = (u8)i;
  }
  u16 const address = 1;
  u8 checksum = (u8)(address >> 8) ^ (u8)address;
  for (u32 i = 0; i < MEMORY_CARD_SECTOR_SIZE; i++) {
    checksum ^= sector[i];
  }

  memory_card_reset_protocol(&card);
  card_write_packet(&card, address, sector, checksum);
  check(card.tx == 0x5C, "write acknowledge 1");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x5D, "write acknowledge 2");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x47, "write good end byte");
  memory_card_receive(&card, 0x00);
  check(!card.ack, "write ends without ack");
  check(std::memcmp(card.data + (iz)address * MEMORY_CARD_SECTOR_SIZE, sector,
                    MEMORY_CARD_SECTOR_SIZE) == 0,
        "write stored the sector");
  check(card.flag == 0x00, "flag clears after a write");

  // Read it back.
  u8 readback[MEMORY_CARD_SECTOR_SIZE] = {};
  memory_card_reset_protocol(&card);
  card_read_packet(&card, address, readback);
  check(std::memcmp(readback, sector, MEMORY_CARD_SECTOR_SIZE) == 0,
        "read returned the written sector");

  // A bad checksum leaves the sector unchanged.
  u8 before[MEMORY_CARD_SECTOR_SIZE];
  mem_copy(before, card.data + (iz)address * MEMORY_CARD_SECTOR_SIZE,
           MEMORY_CARD_SECTOR_SIZE);
  u8 bad_sector[MEMORY_CARD_SECTOR_SIZE];
  mem_copy(bad_sector, sector, MEMORY_CARD_SECTOR_SIZE);
  bad_sector[0] ^= 0xFF;

  memory_card_reset_protocol(&card);
  card_write_packet(&card, address, bad_sector, checksum);
  memory_card_receive(&card, 0x00);
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x4E, "bad checksum end byte");
  check(std::memcmp(card.data + (iz)address * MEMORY_CARD_SECTOR_SIZE, before,
                    MEMORY_CARD_SECTOR_SIZE) == 0,
        "bad checksum leaves the sector unchanged");

  // An out-of-range sector reports FFFFh and aborts.
  memory_card_reset_protocol(&card);
  memory_card_receive(&card, MEMORY_CARD_ADDRESS);
  memory_card_receive(&card, 'R');
  memory_card_receive(&card, 0x00);
  memory_card_receive(&card, 0x00);
  memory_card_receive(&card, 0x04);
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x5C, "invalid sector acknowledge 1");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0x5D, "invalid sector acknowledge 2");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0xFF, "invalid confirmed address MSB");
  memory_card_receive(&card, 0x00);
  check(card.tx == 0xFF, "invalid confirmed address LSB");
  memory_card_receive(&card, 0x00);
  check(!card.ack, "invalid sector aborts");

  // A packet reset clears protocol state but keeps the card image.
  memory_card_reset_protocol(&card);
  check(std::memcmp(card.data + (iz)address * MEMORY_CARD_SECTOR_SIZE, sector,
                    MEMORY_CARD_SECTOR_SIZE) == 0,
        "protocol reset preserves the card image");

  arena_destroy(arena);
}

void test_trace_dev() {
  char const* path = "slopstation_trace_dev_test.txt";
  TraceDev trace{};
  check(trace_dev_open(&trace, path, 7), "trace opens");

  // Only the selected field is recorded.
  trace_dev_access(&trace, 6, 100, 0x80001000, "cd", 1, false, 0x22);
  check(trace.lines == 0, "trace ignores other fields");
  trace_dev_access(&trace, 7, 101, 0x80001000, "cd", 1, false, 0x22);
  trace_dev_access(&trace, 7, 102, 0x80001004, "irq", 0, true, 0x4);
  check(trace.lines == 2, "trace counts device accesses");

  u32 const hot_pc = 0x80002000;
  for (u32 i = 0; i < 70; i++) {
    trace_dev_sample(&trace, 7, hot_pc);
  }
  trace_dev_sample(&trace, 7, 0x80003000);
  check(trace.samples == 71, "trace counts samples");
  check(trace.pc_entries == 2, "trace tracks distinct PCs");

  // The access log stops at the cap but the PC samples continue.
  for (u32 i = 2; i < TRACE_DEV_MAX_LINES; i++) {
    trace_dev_access(&trace, 7, 101 + i, 0x80001000 + i, "spu", 0, true, 0);
  }
  check(trace.lines == TRACE_DEV_MAX_LINES && !trace.cap_hit,
        "access log reaches the cap");
  trace_dev_access(&trace, 7, 103, 0x80001000, "spu", 0, true, 0);
  check(trace.cap_hit && trace.lines == TRACE_DEV_MAX_LINES,
        "trace caps access lines");
  trace_dev_sample(&trace, 7, 0x80004000);
  check(trace.samples == 72, "samples continue after the cap");

  trace_dev_field_end(&trace);
  check(trace.finished, "trace field ends once");

  FILE* file = std::fopen(path, "r");
  check(file != nullptr, "trace file readable");
  char line[256] = {};
  bool saw_top = false;
  bool saw_hot = false;
  bool saw_last = false;
  while (std::fgets(line, (int)sizeof(line), file)) {
    if (std::strstr(line, "# top-pcs")) {
      saw_top = true;
    }
    if (std::strstr(line, "# last-pcs")) {
      saw_last = true;
    }
    if (std::strstr(line, "80002000 70")) {
      saw_hot = true;
    }
  }
  std::fclose(file);
  check(saw_top && saw_last && saw_hot, "trace dumps top and last PCs");
  trace_dev_close(&trace);
  std::remove(path);
}

static s32 rsp_test_hex_value(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

static bool rsp_test_decode_packet(char const* data, iz len, char* out, iz cap,
                                   iz* out_len) {
  *out_len = 0;
  if (len < 4) {
    return false;
  }
  iz payload_len = len - 4;
  if (data[0] != RSP_START || data[payload_len + 1] != RSP_END) {
    return false;
  }
  s32 high = rsp_test_hex_value(data[payload_len + 2]);
  s32 low = rsp_test_hex_value(data[payload_len + 3]);
  if (high < 0 || low < 0) {
    return false;
  }
  u8 expected = (u8)((u32)high << 4 | (u32)low);
  if (rsp_checksum(data + 1, payload_len) != expected) {
    return false;
  }
  if (payload_len > cap) {
    return false;
  }
  if (payload_len > 0) {
    mem_copy(out, data + 1, payload_len);
  }
  *out_len = rsp_unescape(out, payload_len);
  return true;
}

void test_rsp_codec() {
  check(rsp_checksum("abc", 3) == 0x26, "rsp checksum");
  check(rsp_checksum("", 0) == 0, "rsp empty checksum");

  char encoded[RSP_ENCODED_MAX] = {};
  iz encoded_len = rsp_encode_packet(encoded, (iz)sizeof(encoded), "abc", 3);
  check(encoded_len == 7, "rsp encoded length");
  check(std::memcmp(encoded, "$abc#26", 7) == 0, "rsp encoded bytes");

  char decoded[RSP_PACKET_MAX] = {};
  iz decoded_len = 0;
  check(rsp_test_decode_packet(encoded, encoded_len, decoded,
                               (iz)sizeof(decoded), &decoded_len),
        "rsp decode");
  check(decoded_len == 3 && std::memcmp(decoded, "abc", 3) == 0,
        "rsp decode payload");

  encoded[6] = '0';
  check(!rsp_test_decode_packet(encoded, encoded_len, decoded,
                                (iz)sizeof(decoded), &decoded_len),
        "rsp bad checksum rejected");
  check(!rsp_test_decode_packet(encoded, 3, decoded, (iz)sizeof(decoded),
                                &decoded_len),
        "rsp short frame rejected");

  u8 raw[] = {0x00, 0x7F, 0xAB, 0xFF};
  char hex[16] = {};
  iz hex_len = rsp_hex_encode(hex, (iz)sizeof(hex), raw, (iz)sizeof(raw));
  check(hex_len == 8 && std::memcmp(hex, "007fabff", 8) == 0, "rsp hex encode");
  u8 roundtrip[8] = {};
  iz roundtrip_len = 0;
  check(rsp_hex_decode(hex, hex_len, roundtrip, (iz)sizeof(roundtrip),
                       &roundtrip_len),
        "rsp hex decode");
  check(roundtrip_len == 4 && std::memcmp(raw, roundtrip, 4) == 0,
        "rsp hex roundtrip");

  char escaped[] = {'a', '}', 'b', 'c'};
  iz unescaped = rsp_unescape(escaped, 4);
  check(unescaped == 3 && escaped[0] == 'a' && escaped[1] == 'B' &&
            escaped[2] == 'c',
        "rsp binary unescape");

  char chunk[16] = {};
  iz chunk_len = rsp_xfer_chunk(chunk, (iz)sizeof(chunk), "abcdef", 6, 0, 3);
  check(chunk_len == 4 && chunk[0] == 'm' &&
            std::memcmp(chunk + 1, "abc", 3) == 0,
        "rsp xfer more chunk");
  chunk_len = rsp_xfer_chunk(chunk, (iz)sizeof(chunk), "abcdef", 6, 3, 3);
  check(chunk_len == 4 && chunk[0] == 'l' &&
            std::memcmp(chunk + 1, "def", 3) == 0,
        "rsp xfer last chunk");
  chunk_len = rsp_xfer_chunk(chunk, (iz)sizeof(chunk), "abcdef", 6, 6, 3);
  check(chunk_len == 1 && chunk[0] == 'l', "rsp xfer empty chunk");
}

void test_sockets() {
  check(os_socket_init(), "socket init");
  u16 port = 0;
  OsSocket listener = os_socket_listen("127.0.0.1", 0, &port);
  check(listener != OS_SOCKET_INVALID, "socket listen");
  check(port != 0, "socket ephemeral port");
  OsSocket client = os_socket_connect("127.0.0.1", port);
  check(client != OS_SOCKET_INVALID, "socket connect");
  OsSocket accepted = os_socket_accept(listener, 1000);
  check(accepted != OS_SOCKET_INVALID, "socket accept");
  check(os_socket_send(client, "hi", 2) == 2, "socket send");
  check(os_socket_wait_readable(accepted, 1000), "socket readable");
  char data[4] = {};
  check(os_socket_recv(accepted, data, 2) == 2 &&
            std::memcmp(data, "hi", 2) == 0,
        "socket recv");
  os_socket_close(accepted);
  os_socket_close(client);
  os_socket_close(listener);
}

void test_mips_disasm() {
  char text[96] = {};
  mips_disasm_word(0x80010000, 0x00000000, text, (iz)sizeof(text));
  check(str_compare(str_from_cstr(text), "nop") == 0, "disasm nop");
  mips_disasm_word(0x80010000, 0x27BDFFE0, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "addiu") &&
            str_contains(str_from_cstr(text), "$sp"),
        "disasm addiu");
  mips_disasm_word(0x80010000, 0x8C820000, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "lw") &&
            str_contains(str_from_cstr(text), "$v0"),
        "disasm lw");
  mips_disasm_word(0x80010000, 0x00851021, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "addu"), "disasm addu");
  mips_disasm_word(0x80010000, 0x03E00008, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "jr") &&
            str_contains(str_from_cstr(text), "$ra"),
        "disasm jr");
  mips_disasm_word(0x80010000, 0x08004000, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "j 0x80010000"), "disasm j");
  mips_disasm_word(0x80010000, 0x11000002, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "beq") &&
            str_contains(str_from_cstr(text), "0x8001000C"),
        "disasm beq target");
  mips_disasm_word(0x80010000, 0x24040005, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "li") &&
            str_contains(str_from_cstr(text), "$a0"),
        "disasm li");
  mips_disasm_word(0x80010000, 0x012A4021, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "addu"), "disasm addu registers");
  mips_disasm_word(0x80010000, 0xFFFFFFFF, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), ".word"), "disasm unknown");

  u32 const rfe = (OP_COP0 << INST_OPCODE_SHIFT) |
                  (COP0_RS_CO << INST_RS_SHIFT) | COP0_FUNCT_RFE;
  mips_disasm_word(0x80010000, rfe, text, (iz)sizeof(text));
  check(str_compare(str_from_cstr(text), "rfe") == 0, "disasm cop0 rfe");

  u32 const cop0_other =
      (OP_COP0 << INST_OPCODE_SHIFT) | (COP0_RS_CO << INST_RS_SHIFT);
  mips_disasm_word(0x80010000, cop0_other, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), ".word"),
        "disasm cop0 non-rfe funct");

  u32 const bc0f =
      (OP_COP0 << INST_OPCODE_SHIFT) | (COP0_RS_BC0 << INST_RS_SHIFT) | 2u;
  mips_disasm_word(0x80010000, bc0f, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "bc0f 0x8001000C"), "disasm bc0f");

  u32 const bc0t = (OP_COP0 << INST_OPCODE_SHIFT) |
                   (COP0_RS_BC0 << INST_RS_SHIFT) | (1u << INST_RT_SHIFT) | 2u;
  mips_disasm_word(0x80010000, bc0t, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "bc0t 0x8001000C"), "disasm bc0t");

  u32 const mfc1 = (OP_COP1 << INST_OPCODE_SHIFT) |
                   (COP_RS_MFC << INST_RS_SHIFT) | (8u << INST_RT_SHIFT) |
                   (4u << INST_RD_SHIFT);
  mips_disasm_word(0x80010000, mfc1, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "mfc1 $t0, $4"), "disasm mfc1");

  u32 const bc2t = (OP_COP2 << INST_OPCODE_SHIFT) |
                   (COP2_RS_BC2 << INST_RS_SHIFT) | (1u << INST_RT_SHIFT) | 2u;
  mips_disasm_word(0x80010000, bc2t, text, (iz)sizeof(text));
  check(str_contains(str_from_cstr(text), "bc2t 0x8001000C"), "disasm bc2t");
}

void test_agent_protocol() {
  char line[] = "fields spu.voice[3].pitch_reg --depth 2";
  char* tokens[16] = {};
  u32 count = agent_tokenize(line, tokens, (iz)countof(tokens));
  check(count == 4, "agent token count");
  check(str_compare(str_from_cstr(tokens[0]), "fields") == 0,
        "agent token command");
  check(str_compare(str_from_cstr(tokens[1]), "spu.voice[3].pitch_reg") == 0,
        "agent token path");

  char quoted[] = "screenshot --file \"C:\\shots\\a b.png\"";
  char* quoted_tokens[8] = {};
  count = agent_tokenize(quoted, quoted_tokens, (iz)countof(quoted_tokens));
  check(count == 3, "agent quoted token count");
  check(str_compare(str_from_cstr(quoted_tokens[2]), "C:\\shots\\a b.png") == 0,
        "agent quoted token value");

  char json[512] = {};
  iz len = agent_json_string(json, (iz)sizeof(json), "C:\\shots\\a \"b\".png");
  check(len > 0, "agent json string length");
  check(str_contains(str_from_cstr(json), "C:\\\\shots\\\\a \\\"b\\\".png"),
        "agent json string escapes");
  check(str_compare(str_from_cstr(json),
                    "\"C:\\\\shots\\\\a \\\"b\\\".png\"") == 0,
        "agent json string quoted");

  len = agent_ok_json(json, (iz)sizeof(json));
  check(str_contains({json, len}, "\"ok\":true") &&
            str_contains({json, len}, "\"proto\":1"),
        "agent ok envelope");

  len = agent_error_json(json, (iz)sizeof(json), "bad_request",
                         "missing address", "use read ADDR");
  check(str_contains({json, len}, "\"ok\":false") &&
            str_contains({json, len}, "\"code\":\"bad_request\"") &&
            str_contains({json, len}, "\"hint\":\"use read ADDR\""),
        "agent error envelope");

  char help[4096] = {};
  len = agent_help_json(help, (iz)sizeof(help));
  check(len > 0 && str_contains({help, len}, "\"name\":\"state\"") &&
            str_contains({help, len}, "\"usage\":\"run-to ADDR") &&
            str_contains({help, len}, "\"name\":\"cd\"") &&
            str_contains({help, len},
                         "\"example\":\"screenshot --file shot.png\""),
        "agent help table");

  len = agent_schema_json(help, (iz)sizeof(help));
  check(len > 0 && str_contains({help, len}, "\"stop_reasons\"") &&
            str_contains({help, len}, "\"frame_limit\"") &&
            str_contains({help, len}, "\"error_codes\"") &&
            str_contains({help, len}, "\"inline_read\":4096"),
        "agent schema contract");
}

void test_debug_server_layout() {
  Arena* arena = arena_create(64 << 20);
  Machine* machine = machine_create(arena, MachineConfig{});
  DebugServerConfig config{};
  DebugServer* server = debug_server_create(arena, machine, config);

  check(debug_server_register_count() == DEBUG_SERVER_REGISTER_COUNT,
        "debug register count");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 0)),
                    "r0") == 0,
        "register r0");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 31)),
                    "r31") == 0,
        "register r31");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 32)),
                    "lo") == 0,
        "register lo");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 33)),
                    "hi") == 0,
        "register hi");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 34)),
                    "pc") == 0,
        "register pc");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 35)),
                    "sr") == 0,
        "register sr");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 39)),
                    "prid") == 0,
        "register prid");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 40)),
                    "gte_data0") == 0,
        "register gte data");
  check(str_compare(str_from_cstr(debug_server_register_name(server, 72)),
                    "gte_ctrl0") == 0,
        "register gte ctrl");
  check(str_compare(str_from_cstr(debug_server_register_name(
                        server, (iz)DEBUG_SERVER_REGISTER_COUNT - 1)),
                    "gte_ctrl31") == 0,
        "register gte ctrl last");
  check(debug_server_register_name(server, DEBUG_SERVER_REGISTER_COUNT) ==
            nullptr,
        "register index bound");

  check(debug_server_register_offset(0) == 0, "register offset 0");
  check(debug_server_register_offset(34) == 34 * 4, "register pc offset");
  check(debug_server_register_offset(DEBUG_SERVER_REGISTER_COUNT - 1) ==
            (DEBUG_SERVER_REGISTER_COUNT - 1) * 4,
        "register last offset");
  check(debug_server_register_offset(DEBUG_SERVER_REGISTER_COUNT) ==
            0xFFFFFFFFu,
        "register offset bound");

  u32 xml_len = 0;
  char const* xml = debug_server_target_xml(server, &xml_len);
  check(xml && xml_len > 0, "target xml present");
  Str xml_text{xml, (iz)xml_len};
  check(str_contains(xml_text, "<architecture>mips</architecture>"),
        "target xml architecture");
  check(str_contains(xml_text, "org.gnu.gdb.mips.cpu"),
        "target xml cpu feature");
  check(str_contains(xml_text, "slopstation.cop0"), "target xml cop0 feature");
  check(str_contains(xml_text, "slopstation.gte"), "target xml gte feature");
  check(str_contains(xml_text,
                     "reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\" "
                     "regnum=\"34\" generic=\"pc\""),
        "target xml pc generic");
  check(str_contains(xml_text, "reg name=\"r29\" bitsize=\"32\" "
                               "type=\"uint32\" regnum=\"29\" generic=\"sp\""),
        "target xml sp generic");

  char chunk[128] = {};
  iz chunk_len =
      rsp_xfer_chunk(chunk, (iz)sizeof(chunk), xml, (iz)xml_len, 0, 64);
  check(chunk_len > 1 && chunk[0] == 'm', "target xml first chunk");
  chunk_len = rsp_xfer_chunk(chunk, (iz)sizeof(chunk), xml, (iz)xml_len,
                             xml_len - 16, 64);
  check(chunk_len > 1 && chunk[0] == 'l', "target xml last chunk");

  arena_destroy(arena);
}
