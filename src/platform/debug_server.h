#pragma once

#include "base.h"

struct Machine;
struct DebugState;
struct DebugServer;

struct DebugServerConfig {
  Str address; // "[host:]port", empty means 127.0.0.1:1234
  bool wait = false;
  bool break_at_entry = false;
  bool json = false;
};

DebugServer* debug_server_create(Arena* arena, Machine* machine,
                                 DebugServerConfig const& config);
bool debug_server_start(DebugServer* server);
void debug_server_destroy(DebugServer* server);

// Returns true when the caller should execute one machine step. While halted
// this processes packets and returns false; the caller should keep calling it.
bool debug_server_should_step(DebugServer* server);
void debug_server_after_step(DebugServer* server);

bool debug_server_arm_entry(DebugServer* server, u32 entry);
// Disc boots have no host-visible PS-EXE header; stop at the first instruction
// executed in main RAM after the BIOS shell hands over.
void debug_server_arm_ram_entry(DebugServer* server);
bool debug_server_has_client(DebugServer const* server);
// True when the server must keep per-instruction control even without a
// client attached: wait mode, an armed entry stop, or an entry breakpoint
// installed before the first client connected.
bool debug_server_requires_control(DebugServer const* server);

// Non-blocking poll for a run with nothing attached: accepts a pending client
// and clears a halt left behind by one that went away. Call once per field, not
// per step.
void debug_server_poll_idle(DebugServer* server);

// The same guest write path RSP memory writes use, exposed for tests that
// verify host-side writes invalidate cached code.
bool debug_server_write_memory(DebugServer* server, u32 address, u32 len,
                               u8 const* data);

// Stable register-table accessors used by the RSP target description and by
// tests that keep the XML and g-packet layouts in sync.
u32 debug_server_register_count();
char const* debug_server_register_name(DebugServer const* server, u32 index);
u32 debug_server_register_offset(u32 index);
char const* debug_server_target_xml(DebugServer const* server, u32* len);
