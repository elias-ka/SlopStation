#pragma once

#include "base.h"

// GDB Remote Serial Protocol packet helpers. The server owns the socket state
// machine; this file provides framing, checksums, hex encoding, and unescaping.
inline constexpr iz RSP_PACKET_MAX = 0x4000;
inline constexpr iz RSP_ENCODED_MAX = RSP_PACKET_MAX * 2 + 8;

// GDB Remote Serial Protocol framing and binary-escaping bytes.
inline constexpr char RSP_START = '$';
inline constexpr char RSP_END = '#';
inline constexpr char RSP_ACK_OK = '+';
inline constexpr char RSP_ACK_BAD = '-';
inline constexpr char RSP_ESCAPE = '}';
inline constexpr u8 RSP_ESCAPE_XOR = 0x20;
inline constexpr u8 RSP_INTERRUPT = 0x03;

struct RspCodec {
  bool no_ack = false;
};

u8 rsp_checksum(char const* data, iz len);
void rsp_set_no_ack(RspCodec* codec, bool no_ack);
bool rsp_ack_required(RspCodec const* codec);

iz rsp_encode_packet(char* out, iz cap, char const* payload, iz len);
bool rsp_decode_packet(char const* data, iz len, char* out, iz cap,
                       iz* out_len);

iz rsp_hex_encode(char* out, iz cap, void const* data, iz len);
bool rsp_hex_decode(char const* text, iz len, void* out, iz cap, iz* out_len);

// Removes RSP binary escaping (0x7D followed by byte XOR 0x20) in place.
iz rsp_unescape(char* data, iz len);

// Returns a qXfer response chunk: 'l' when the range ends the payload, 'm'
// when more remains. `count` is the requested byte count.
iz rsp_xfer_chunk(char* out, iz cap, char const* data, iz len, u32 offset,
                  u32 count);
