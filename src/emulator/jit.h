#pragma once

#include "block_cache.h"

// Creates the optional host-code backend. The returned table is owned by the
// caller's arena; CodeCache::jit stays null when the JIT is unavailable.
JitBackend* jit_create(Arena* arena);

// True when this host has an x86-64 code generator. The CLI uses this to
// resolve `--jit auto`; a false result leaves the interpreter in place.
bool jit_host_supported();

// Number of blocks successfully compiled by this backend.
u64 jit_compile_count(JitBackend* jit);

// Number of fastmem callsites patched to their checked slow stub.
u64 jit_patch_count(JitBackend* jit);
