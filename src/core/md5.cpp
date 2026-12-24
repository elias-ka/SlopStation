#include "md5.h"

#include <bit>

// RFC 1321 per-round additive constants and rotation amounts.
static constexpr u32 MD5_K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
    0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
    0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
    0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
    0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
    0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
    0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
    0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
    0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

static constexpr u32 MD5_S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static constexpr u32 MD5_INITIAL_STATE[4] = {
    0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u,
};
static constexpr iz MD5_BLOCK_SIZE = 64;
static constexpr iz MD5_WORD_COUNT = 16;
static constexpr iz MD5_LENGTH_OFFSET = 56;
static constexpr u8 MD5_PADDING_BYTE = 0x80;
static constexpr iz MD5_DIGEST_BYTES = 16;
static constexpr iz MD5_HEX_LENGTH = 32;

static u32 read_le32(u8 const* p) {
  return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
         ((u32)p[3] << 24);
}

static void write_le32(u8* p, u32 value) {
  p[0] = (u8)value;
  p[1] = (u8)(value >> 8);
  p[2] = (u8)(value >> 16);
  p[3] = (u8)(value >> 24);
}

static void md5_block(u32 state[4], u8 const* block) {
  u32 words[MD5_WORD_COUNT];
  for (iz i = 0; i < MD5_WORD_COUNT; i++) {
    words[i] = read_le32(block + i * 4);
  }

  u32 a = state[0];
  u32 b = state[1];
  u32 c = state[2];
  u32 d = state[3];
  for (iz i = 0; i < 64; i++) {
    u32 f;
    u32 g;
    if (i < 16) {
      f = (b & c) | (~b & d);
      g = (u32)i;
    } else if (i < 32) {
      f = (d & b) | (~d & c);
      g = (u32)(5 * i + 1) & 15u;
    } else if (i < 48) {
      f = b ^ c ^ d;
      g = (u32)(3 * i + 5) & 15u;
    } else {
      f = c ^ (b | ~d);
      g = (u32)(7 * i) & 15u;
    }
    u32 temp = d;
    d = c;
    c = b;
    b = b + std::rotl(a + f + MD5_K[i] + words[g], (int)MD5_S[i]);
    a = temp;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
}

Md5Digest md5_hash(u8 const* data, iz size) {
  u32 state[4];
  mem_copy(state, MD5_INITIAL_STATE, (iz)sizeof(state));
  iz offset = 0;
  while (size - offset >= MD5_BLOCK_SIZE) {
    md5_block(state, data + offset);
    offset += MD5_BLOCK_SIZE;
  }

  u8 tail[MD5_BLOCK_SIZE] = {};
  iz remaining = size - offset;
  if (remaining > 0) {
    mem_copy(tail, data + offset, remaining);
  }
  tail[remaining] = MD5_PADDING_BYTE;
  if (remaining >= MD5_LENGTH_OFFSET) {
    md5_block(state, tail);
    mem_zero(tail, (iz)sizeof(tail));
  }
  u64 bits = (u64)size * 8u;
  for (iz i = 0; i < 8; i++) {
    tail[MD5_LENGTH_OFFSET + i] = (u8)(bits >> (8 * i));
  }
  md5_block(state, tail);

  Md5Digest digest{};
  for (iz i = 0; i < 4; i++) {
    write_le32(digest.bytes + i * 4, state[i]);
  }
  return digest;
}

void md5_hex(Md5Digest digest, char out[33]) {
  static constexpr char HEX[] = "0123456789abcdef";
  for (iz i = 0; i < MD5_DIGEST_BYTES; i++) {
    u8 value = digest.bytes[i];
    out[i * 2] = HEX[value >> 4];
    out[i * 2 + 1] = HEX[value & 15];
  }
  out[MD5_HEX_LENGTH] = '\0';
}
