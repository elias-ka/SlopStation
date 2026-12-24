#include "rsp.h"

static constexpr char HEX_DIGITS[] = "0123456789abcdef";
// '$' + payload + '#' + two checksum hex digits.
static constexpr iz RSP_PACKET_OVERHEAD = 4;
static constexpr char RSP_XFER_MORE = 'm';
static constexpr char RSP_XFER_LAST = 'l';

static void write_hex_byte(char* out, u8 value) {
  out[0] = HEX_DIGITS[value >> 4];
  out[1] = HEX_DIGITS[value & 0xFu];
}

static s32 hex_value(char c) {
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

u8 rsp_checksum(char const* data, iz len) {
  u32 sum = 0;
  for (iz i = 0; i < len; i++) {
    sum += (u8)data[i];
  }
  return (u8)(sum & 0xFFu);
}

void rsp_set_no_ack(RspCodec* codec, bool no_ack) {
  CHECK(codec);
  codec->no_ack = no_ack;
}

bool rsp_ack_required(RspCodec const* codec) {
  CHECK(codec);
  return !codec->no_ack;
}

iz rsp_encode_packet(char* out, iz cap, char const* payload, iz len) {
  CHECK(out);
  CHECK(payload || len == 0);
  if (len < 0 || cap < len + RSP_PACKET_OVERHEAD) {
    return 0;
  }
  iz at = 0;
  out[at++] = RSP_START;
  if (len > 0) {
    mem_copy(out + at, payload, len);
    at += len;
  }
  out[at++] = RSP_END;
  write_hex_byte(out + at, rsp_checksum(payload, len));
  at += 2;
  return at;
}

bool rsp_decode_packet(char const* data, iz len, char* out, iz cap,
                       iz* out_len) {
  CHECK(data);
  CHECK(out);
  CHECK(out_len);
  *out_len = 0;
  if (len < RSP_PACKET_OVERHEAD) {
    return false;
  }
  iz payload_len = len - RSP_PACKET_OVERHEAD;
  if (data[0] != RSP_START || data[payload_len + 1] != RSP_END) {
    return false;
  }
  s32 high = hex_value(data[payload_len + 2]);
  s32 low = hex_value(data[payload_len + 3]);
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

iz rsp_hex_encode(char* out, iz cap, void const* data, iz len) {
  CHECK(out);
  CHECK(data || len == 0);
  if (len < 0 || len * 2 > cap) {
    return 0;
  }
  u8 const* bytes = (u8 const*)data;
  for (iz i = 0; i < len; i++) {
    write_hex_byte(out + i * 2, bytes[i]);
  }
  return len * 2;
}

bool rsp_hex_decode(char const* text, iz len, void* out, iz cap, iz* out_len) {
  CHECK(text);
  CHECK(out);
  CHECK(out_len);
  *out_len = 0;
  iz byte_count = len / 2;
  if (len < 0 || (len & 1) != 0 || byte_count > cap) {
    return false;
  }
  u8* bytes = (u8*)out;
  for (iz i = 0; i < len; i += 2) {
    s32 high = hex_value(text[i]);
    s32 low = hex_value(text[i + 1]);
    if (high < 0 || low < 0) {
      return false;
    }
    bytes[i / 2] = (u8)((u32)high << 4 | (u32)low);
  }
  *out_len = byte_count;
  return true;
}

iz rsp_unescape(char* data, iz len) {
  CHECK(data || len == 0);
  iz read = 0;
  iz write = 0;
  while (read < len) {
    char c = data[read++];
    if (c == RSP_ESCAPE && read < len) {
      c = (char)(data[read++] ^ RSP_ESCAPE_XOR);
    }
    data[write++] = c;
  }
  return write;
}

iz rsp_xfer_chunk(char* out, iz cap, char const* data, iz len, u32 offset,
                  u32 count) {
  CHECK(out);
  CHECK(data || len == 0);
  if (offset > (u32)len || cap < 2) {
    return 0;
  }
  u32 remaining = (u32)len - offset;
  u32 take = remaining < count ? remaining : count;
  if ((iz)take + 1 > cap) {
    take = (u32)(cap - 1);
  }
  out[0] = remaining > take ? RSP_XFER_MORE : RSP_XFER_LAST;
  if (take > 0) {
    mem_copy(out + 1, data + offset, (iz)take);
  }
  return (iz)take + 1;
}
