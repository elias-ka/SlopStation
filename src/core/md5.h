#pragma once

#include "base.h"

struct Md5Digest {
  u8 bytes[16];
};

static_assert(sizeof(Md5Digest) == 16, "MD5 digest is 16 raw bytes");

inline constexpr iz MD5_HEX_LENGTH = 32;

// Computes MD5 over `size` bytes at `data`. Used to identify known BIOS
// images; no allocation.
Md5Digest md5_hash(u8 const* data, iz size);

// Formats `digest` as MD5_HEX_LENGTH lowercase hex characters plus a terminator.
void md5_hex(Md5Digest digest, char out[MD5_HEX_LENGTH + 1]);
