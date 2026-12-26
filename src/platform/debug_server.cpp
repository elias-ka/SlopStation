#include "debug_server.h"

#include "log.h"
#include "str_format.h"

#include "agent_protocol.h"
#include "debug_state.h"
#include "machine.h"
#include "mips_disasm.h"
#include "rsp.h"
#include "stb_image_write.h"

#include <cstdarg>
#include <cstdio>
#include <print>

enum class RegKind : u8 {
  Gpr,
  Lo,
  Hi,
  Pc,
  Cop0,
  GteData,
  GteCtrl,
};

inline constexpr u32 DEBUG_GPR_COUNT = 32;
inline constexpr u32 DEBUG_CPU_STATE_REG_COUNT = 3; // lo, hi, pc
inline constexpr u32 DEBUG_COP0_REG_COUNT = 5;
inline constexpr u32 DEBUG_GTE_DATA_COUNT = 32;
inline constexpr u32 DEBUG_GTE_CTRL_COUNT = 32;
inline constexpr u32 DEBUG_REG_LO = DEBUG_GPR_COUNT;
inline constexpr u32 DEBUG_REG_HI = DEBUG_REG_LO + 1;
inline constexpr u32 DEBUG_REG_PC = DEBUG_REG_HI + 1;
inline constexpr u32 DEBUG_REG_COP0_START =
    DEBUG_REG_LO + DEBUG_CPU_STATE_REG_COUNT;
inline constexpr u32 DEBUG_REG_GTE_START =
    DEBUG_REG_COP0_START + DEBUG_COP0_REG_COUNT;
inline constexpr u32 DEBUG_REG_SP = 29;
inline constexpr u32 DEBUG_REG_INVALID_OFFSET = 0xFFFFFFFFu;
inline constexpr u32 DEBUG_MAX_BREAKPOINTS = 64;
inline constexpr u32 DEBUG_REG_COUNT =
    DEBUG_REG_GTE_START + DEBUG_GTE_DATA_COUNT + DEBUG_GTE_CTRL_COUNT;

inline constexpr u32 DEBUG_POLL_TIMEOUT_MS = 50;
inline constexpr iz DEBUG_RESPONSE_TEXT_MAX = 16384;
inline constexpr iz DEBUG_AGENT_LINE_MAX = AGENT_REQUEST_LINE_MAX;
inline constexpr u32 DEBUG_AGENT_MAX_TOKENS = 16;
inline constexpr u32 DEBUG_RSP_MEMORY_BLOCK_MAX = 0x1000;
inline constexpr u32 DEBUG_DISAS_DEFAULT_COUNT = 8;
inline constexpr u32 DEBUG_DISAS_MAX_COUNT = AGENT_DISAS_MAX;
inline constexpr u32 DEBUG_FILE_READ_MAX = AGENT_FILE_READ_MAX;
inline constexpr u32 DEBUG_FILE_CHUNK_BYTES = 4096;
inline constexpr u32 DEBUG_INLINE_READ_MAX = AGENT_INLINE_READ_MAX;
inline constexpr u32 DEBUG_WRITE_MAX_BYTES = 4096;
inline constexpr u32 DEBUG_READ_DEFAULT_LENGTH = 64;
inline constexpr u32 DEBUG_FIELD_DEFAULT_LIMIT = 32;
inline constexpr u32 DEBUG_RAM_ENTRY_BASE = 0x80000000u;
inline constexpr u32 DEBUG_RAM_ENTRY_END = DEBUG_RAM_ENTRY_BASE + BUS_RAM_SIZE;
inline constexpr u32 DEBUG_IO_PORT_BASE = 0x1F801000u;
inline constexpr u32 DEBUG_IO_PORT_END = 0x1F802000u;

inline constexpr u32 DEBUG_VRAM_BYTES_PER_PIXEL = 2;
inline constexpr u32 DEBUG_VRAM_BYTES =
    GPU_VRAM_WIDTH * GPU_VRAM_HEIGHT * DEBUG_VRAM_BYTES_PER_PIXEL;
inline constexpr u64 FNV1A_64_OFFSET_BASIS = 14695981039346656037ull;
inline constexpr u64 FNV1A_64_PRIME = 1099511628211ull;

inline constexpr u32 AGENT_DEFAULT_MAX_CYCLES = 10'000'000;
inline constexpr u32 AGENT_DEFAULT_MAX_FRAMES = 0;
inline constexpr u32 AGENT_DEFAULT_TIMEOUT_MS = 2000;
inline constexpr u64 AGENT_NS_PER_MS = 1'000'000ull;
inline constexpr u32 AGENT_DIFF_HEX_MAX_BYTES = 8;
inline constexpr u32 AGENT_TRACE_DEFAULT_PCS = 16;
inline constexpr u32 AGENT_SCREENSHOT_BYTES_PER_PIXEL = 4;

inline constexpr u32 RSP_CONSOLE_CHUNK_BYTES = 512;
inline constexpr char QXFER_FEATURES_PREFIX[] = "qXfer:features:read:";
inline constexpr char QREGISTER_INFO_PREFIX[] = "qRegisterInfo";
inline constexpr char QRCMD_PREFIX[] = "qRcmd,";
inline constexpr char QOFFSETS_RESPONSE[] = "Text=0;Data=0;Bss=0";
inline constexpr char TARGET_TRIPLE[] = "mipsel-unknown-none";
inline constexpr char AGENT_INTERRUPT_COMMAND[] = "interrupt";
inline constexpr char RSP_SIGNAL_TRAP = '5';
inline constexpr char RSP_SIGNAL_INTERRUPT = '2';

inline constexpr char const* TRACE_REGIONS[] = {
    "cd", "sio", "sio1", "timer", "irq", "spu", "mdec", "dma", "io", "gpu",
};
inline constexpr u32 TRACE_REGION_COUNT = (u32)countof(TRACE_REGIONS);
inline constexpr u32 TRACE_FALLBACK_REGION = TRACE_REGION_COUNT - 1;

struct RegDef {
  char name[16];
  RegKind kind;
  u8 index;
  bool writable;
};

struct Breakpoint {
  u32 pc;
  u32 id;
  u32 hits;
  bool used;
};

struct DebugTraceAccess {
  u32 pc;
  u32 offset;
  u32 value;
  u64 cycles;
  u8 region;
  bool write;
};

inline constexpr u32 DEBUG_TRACE_RING = AGENT_TRACE_RING;
inline constexpr u32 DEBUG_HIT_COUNT = 8;
inline constexpr u32 DEBUG_RSP_CONSOLE_PAYLOAD_MAX =
    1 + RSP_CONSOLE_CHUNK_BYTES * 2 + 1;

struct DebugServer {
  Machine* machine;
  DebugState* state;
  char host[AGENT_ADDRESS_HOST_MAX];
  u16 port;
  u16 bound_port;
  OsSocket listener;
  OsSocket client;

  bool wait;
  bool json;
  bool halted;
  // Set once a client has attached. A halt left behind by a client that went
  // away must not survive, but the startup halt from `wait` must.
  bool had_client;
  bool single_step;
  bool no_ack;
  bool skip_valid;
  bool ram_entry_armed;
  u32 skip_pc;

  // Agent-mode run control.
  u32 agent_step_remaining;
  u32 agent_cycles_remaining;
  u32 agent_frames_remaining;
  u32 agent_run_to_pc;
  bool agent_run_to_valid;
  u64 agent_timeout_ns;
  u64 agent_start_ns;
  u64 agent_start_cycles;
  u64 agent_last_cycles;
  u32 agent_frames_run;
  char agent_line[DEBUG_AGENT_LINE_MAX];
  iz agent_line_len;
  bool agent_line_too_long;
  char const* agent_command;
  char snapshot_names[DEBUG_SNAPSHOT_SLOTS][DEBUG_AGENT_LINE_MAX];
  u32 trace_pc[DEBUG_TRACE_RING];
  u32 trace_pc_head;
  u32 trace_pc_count;
  u32 hit_pc[DEBUG_HIT_COUNT];
  u32 hit_count[DEBUG_HIT_COUNT];
  u32 hit_slots;
  DebugTraceAccess trace_access[DEBUG_TRACE_RING];
  u32 trace_access_head;
  u32 trace_access_count;
  u64 trace_access_total;

  RegDef regs[DEBUG_REG_COUNT];
  char xml[DEBUG_RESPONSE_TEXT_MAX];
  u32 xml_len;
  Breakpoint breakpoints[DEBUG_MAX_BREAKPOINTS];

  char response[RSP_ENCODED_MAX];
  char text[DEBUG_RESPONSE_TEXT_MAX];
};

struct TextBuffer {
  char* data;
  iz cap;
  iz len;
  bool truncated = false;
};

static void debug_trace_callback(void* ctx, char const* region, u32 offset,
                                 bool write, u32 value);

static void text_append(TextBuffer* text, Str value) {
  if (text->len + value.len >= text->cap) {
    text->truncated = true;
    value.len = text->cap > text->len ? text->cap - text->len - 1 : 0;
  }
  if (value.len > 0) {
    mem_copy(text->data + text->len, value.data, value.len);
    text->len += value.len;
  }
}

static void text_appendf(TextBuffer* text, char const* format, ...) {
  if (text->len >= text->cap - 1) {
    text->truncated = true;
    return;
  }
  va_list args;
  va_start(args, format);
  int written = std::vsnprintf(text->data + text->len,
                               (size_t)(text->cap - text->len), format, args);
  va_end(args);
  if (written > 0) {
    if ((iz)written >= text->cap - text->len) {
      text->truncated = true;
    }
    text->len += (iz)written;
    if (text->len >= text->cap) {
      text->len = text->cap - 1;
    }
  }
}

static void text_append_json_string(TextBuffer* text, char const* value) {
  char escaped[DEBUG_AGENT_LINE_MAX * 6 + 4] = {};
  iz const len = agent_json_string(escaped, (iz)sizeof(escaped), value);
  if (len > 0) {
    text_append(text, {escaped, len});
  }
}

// Strict base-10/base-16 parsers: reject bad characters, empty strings, and
// values above u32 so overflow never turns a bound or address into 0.
static bool parse_hex_u32(char const* text, iz len, u32* out) {
  if (!out || !text || len <= 0) {
    return false;
  }
  u64 value = 0;
  for (iz i = 0; i < len; i++) {
    char c = text[i];
    u32 digit = 0;
    if (c >= '0' && c <= '9') {
      digit = (u32)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = (u32)(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      digit = (u32)(c - 'A' + 10);
    } else {
      return false;
    }
    value = value * 16u + digit;
    if (value > 0xFFFFFFFFu) {
      return false;
    }
  }
  *out = (u32)value;
  return true;
}

static bool parse_dec_u32(char const* text, iz len, u32* out) {
  if (!out || !text || len <= 0) {
    return false;
  }
  u64 value = 0;
  for (iz i = 0; i < len; i++) {
    char c = text[i];
    if (c < '0' || c > '9') {
      return false;
    }
    value = value * 10u + (u32)(c - '0');
    if (value > 0xFFFFFFFFu) {
      return false;
    }
  }
  *out = (u32)value;
  return true;
}

static bool parse_u32_hex(char const* text, u32* out) {
  return parse_hex_u32(text, text ? (iz)strlen(text) : 0, out);
}

static bool parse_u32_auto(char const* text, u32* out) {
  if (!out || !text || !text[0]) {
    return false;
  }
  if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    return parse_hex_u32(text + 2, (iz)strlen(text + 2), out);
  }
  return parse_dec_u32(text, (iz)strlen(text), out);
}

static void init_registers(DebugServer* server) {
  u32 at = 0;
  for (u32 i = 0; i < DEBUG_GPR_COUNT; i++) {
    RegDef& reg = server->regs[at++];
    std::snprintf(reg.name, sizeof(reg.name), "r%u", i);
    reg.kind = RegKind::Gpr;
    reg.index = (u8)i;
    reg.writable = i != 0;
  }
  server->regs[at++] = {"lo", RegKind::Lo, 0, true};
  server->regs[at++] = {"hi", RegKind::Hi, 0, true};
  server->regs[at++] = {"pc", RegKind::Pc, 0, true};

  static constexpr char const* CP0_NAMES[] = {"sr", "badvaddr", "cause", "epc",
                                              "prid"};
  static constexpr u8 CP0_INDEX[] = {12, 8, 13, 14, 15};
  static_assert(countof(CP0_NAMES) == (iz)DEBUG_COP0_REG_COUNT &&
                countof(CP0_INDEX) == (iz)DEBUG_COP0_REG_COUNT);
  for (u32 i = 0; i < DEBUG_COP0_REG_COUNT; i++) {
    RegDef& reg = server->regs[at++];
    std::snprintf(reg.name, sizeof(reg.name), "%s", CP0_NAMES[i]);
    reg.kind = RegKind::Cop0;
    reg.index = CP0_INDEX[i];
    reg.writable = i + 1 != DEBUG_COP0_REG_COUNT;
  }
  for (u32 i = 0; i < DEBUG_GTE_DATA_COUNT; i++) {
    RegDef& reg = server->regs[at++];
    std::snprintf(reg.name, sizeof(reg.name), "gte_data%u", i);
    reg.kind = RegKind::GteData;
    reg.index = (u8)i;
    reg.writable = true;
  }
  for (u32 i = 0; i < DEBUG_GTE_CTRL_COUNT; i++) {
    RegDef& reg = server->regs[at++];
    std::snprintf(reg.name, sizeof(reg.name), "gte_ctrl%u", i);
    reg.kind = RegKind::GteCtrl;
    reg.index = (u8)i;
    reg.writable = true;
  }
  CHECK(at == DEBUG_REG_COUNT);
}

static void build_xml(DebugServer* server) {
  TextBuffer text = {server->xml, (iz)sizeof(server->xml), 0};
  text_appendf(&text,
               "<?xml version=\"1.0\"?>\n<target version=\"1.0\">\n"
               "<architecture>mips</architecture>\n"
               "<feature name=\"org.gnu.gdb.mips.cpu\">\n");
  for (u32 i = 0; i < DEBUG_REG_COUNT; i++) {
    if (i == DEBUG_REG_COP0_START) {
      text_appendf(&text,
                   "</feature>\n<feature name=\"slopstation.cop0\">\n");
    } else if (i == DEBUG_REG_GTE_START) {
      text_appendf(&text,
                   "</feature>\n<feature name=\"slopstation.gte\">\n");
    }
    RegDef const& reg = server->regs[i];
    char const* generic = i == DEBUG_REG_PC   ? " generic=\"pc\""
                          : i == DEBUG_REG_SP ? " generic=\"sp\""
                                              : "";
    char const* type = i == DEBUG_REG_PC ? "code_ptr" : "uint32";
    text_appendf(&text,
                 "<reg name=\"%s\" bitsize=\"32\" type=\"%s\" "
                 "regnum=\"%u\"%s/>\n",
                 reg.name, type, i, generic);
  }
  text_appendf(&text, "</feature>\n</target>\n");
  server->xml_len = (u32)text.len;
}

static u32 read_reg(DebugServer* server, RegDef const& reg) {
  Machine* machine = server->machine;
  switch (reg.kind) {
  case RegKind::Gpr:
    return machine->cpu.gpr[reg.index];
  case RegKind::Lo:
    return machine->cpu.lo;
  case RegKind::Hi:
    return machine->cpu.hi;
  case RegKind::Pc:
    return machine->cpu.pc;
  case RegKind::Cop0:
    return machine->cpu.cop0[reg.index];
  case RegKind::GteData:
    return gte_read_data(&machine->cpu.gte, reg.index);
  case RegKind::GteCtrl:
    return gte_read_control(&machine->cpu.gte, reg.index);
  }
  NOTREACHED();
}

static void write_reg(DebugServer* server, RegDef const& reg, u32 value) {
  Machine* machine = server->machine;
  if (!reg.writable) {
    return;
  }
  switch (reg.kind) {
  case RegKind::Gpr:
    machine->cpu.gpr[reg.index] = value;
    break;
  case RegKind::Lo:
    machine->cpu.lo = value;
    break;
  case RegKind::Hi:
    machine->cpu.hi = value;
    break;
  case RegKind::Pc:
    machine->cpu.pc = value;
    machine->cpu.next_pc = value + 4;
    machine->cpu.current_pc = value;
    machine->cpu.delay_next = false;
    machine->cpu.in_delay_slot = false;
    machine->cpu.pending_load.valid = false;
    machine->cpu.previous_load.valid = false;
    machine->cpu.exception_taken = false;
    break;
  case RegKind::Cop0:
    machine->cpu.cop0[reg.index] = value;
    if (reg.index == COP0_SR) {
      interrupts_update_cpu(&machine->interrupts, &machine->cpu);
    }
    break;
  case RegKind::GteData:
    gte_write_data(&machine->cpu.gte, reg.index, value);
    break;
  case RegKind::GteCtrl:
    gte_write_control(&machine->cpu.gte, reg.index, value);
    break;
  }
}

static void close_socket(OsSocket* socket) {
  if (*socket != OS_SOCKET_INVALID) {
    os_socket_close(*socket);
    *socket = OS_SOCKET_INVALID;
  }
}

static void reset_client_state(DebugServer* server) {
  server->no_ack = false;
  server->single_step = false;
  server->skip_valid = false;
  server->skip_pc = 0;
  server->agent_line_len = 0;
}

// A short or failed send closes the client so a broken socket cannot leave
// the request/response stream silently desynchronized.
static bool send_all(DebugServer* server, char const* data, iz len) {
  iz sent = 0;
  while (sent < len) {
    iz n = os_socket_send(server->client, data + sent, len - sent);
    if (n <= 0) {
      LOG_ERROR(Host, "debug connection send failed");
      close_socket(&server->client);
      server->halted = server->wait;
      return false;
    }
    sent += n;
  }
  return true;
}

static void send_packet(DebugServer* server, char const* payload, iz len) {
  iz encoded = rsp_encode_packet(server->response, (iz)sizeof(server->response),
                                 payload, len);
  if (encoded <= 0) {
    LOG_ERROR(Host, "debug response could not be encoded");
    close_socket(&server->client);
    server->halted = server->wait;
    return;
  }
  send_all(server, server->response, encoded);
}

static void send_empty(DebugServer* server) { send_packet(server, "", 0); }

static void send_error(DebugServer* server) { send_packet(server, "E01", 3); }

static void send_ok(DebugServer* server) { send_packet(server, "OK", 2); }

static void send_stop(DebugServer* server, char signal, bool swbreak) {
  char payload[64];
  int len = std::snprintf(payload, sizeof(payload), "T0%cthread:1;%s", signal,
                          swbreak ? "swbreak:;" : "");
  if (len > 0) {
    send_packet(server, payload, (iz)len);
  }
}

static bool read_byte(DebugServer* server, char* out, u32 timeout_ms) {
  if (server->client == OS_SOCKET_INVALID) {
    return false;
  }
  if (!os_socket_wait_readable(server->client, timeout_ms)) {
    return false;
  }
  iz n = os_socket_recv(server->client, out, 1);
  if (n == 1) {
    return true;
  }
  if (n <= 0) {
    close_socket(&server->client);
    server->halted = true;
  }
  return false;
}

static bool receive_packet(DebugServer* server, char* payload, iz cap, iz* len,
                           u32 timeout_ms, bool* interrupt) {
  *len = 0;
  *interrupt = false;
  for (;;) {
    char c = 0;
    if (!read_byte(server, &c, timeout_ms)) {
      return false;
    }
    if ((u8)c == RSP_INTERRUPT) {
      *interrupt = true;
      return true;
    }
    if (c == RSP_ACK_OK || c == RSP_ACK_BAD || c == '\r' || c == '\n' ||
        c == 0) {
      continue;
    }
    if (c != RSP_START) {
      continue;
    }
    iz body_len = 0;
    bool have_hash = false;
    while (body_len < cap && read_byte(server, &c, timeout_ms)) {
      if (c == RSP_END) {
        have_hash = true;
        break;
      }
      payload[body_len++] = c;
    }
    if (!have_hash) {
      return false;
    }
    char checksum_text[2] = {};
    if (!read_byte(server, &checksum_text[0], timeout_ms) ||
        !read_byte(server, &checksum_text[1], timeout_ms)) {
      return false;
    }
    u32 expected = 0;
    if (!parse_hex_u32(checksum_text, 2, &expected) ||
        rsp_checksum(payload, body_len) != (u8)expected) {
      if (!server->no_ack && !send_all(server, "-", 1)) {
        return false;
      }
      continue;
    }
    if (!server->no_ack && !send_all(server, "+", 1)) {
      return false;
    }
    *len = rsp_unescape(payload, body_len);
    return true;
  }
}

static Breakpoint* breakpoint_find_entry(DebugServer* server, u32 pc) {
  for (u32 i = 0; i < DEBUG_MAX_BREAKPOINTS; i++) {
    if (server->breakpoints[i].used && server->breakpoints[i].pc == pc) {
      return &server->breakpoints[i];
    }
  }
  return nullptr;
}

static bool breakpoint_find(DebugServer* server, u32 pc) {
  return breakpoint_find_entry(server, pc) != nullptr;
}

static Breakpoint* breakpoint_free_slot(DebugServer* server) {
  for (u32 i = 0; i < DEBUG_MAX_BREAKPOINTS; i++) {
    if (!server->breakpoints[i].used) {
      return &server->breakpoints[i];
    }
  }
  return nullptr;
}

static u32 breakpoint_next_id(DebugServer* server) {
  u32 next_id = 1;
  for (u32 i = 0; i < DEBUG_MAX_BREAKPOINTS; i++) {
    if (server->breakpoints[i].used && server->breakpoints[i].id >= next_id) {
      next_id = server->breakpoints[i].id + 1;
    }
  }
  return next_id;
}

static Breakpoint* breakpoint_add(DebugServer* server, u32 pc) {
  Breakpoint* entry = breakpoint_find_entry(server, pc);
  if (entry) {
    return entry;
  }
  entry = breakpoint_free_slot(server);
  if (!entry) {
    return nullptr;
  }
  *entry = {pc, breakpoint_next_id(server), 0, true};
  return entry;
}

static bool breakpoint_remove(DebugServer* server, u32 pc) {
  Breakpoint* entry = breakpoint_find_entry(server, pc);
  if (!entry) {
    return false;
  }
  *entry = {};
  return true;
}

static bool breakpoint_remove_id(DebugServer* server, u32 id) {
  for (u32 i = 0; i < DEBUG_MAX_BREAKPOINTS; i++) {
    if (server->breakpoints[i].used && server->breakpoints[i].id == id) {
      server->breakpoints[i] = {};
      return true;
    }
  }
  return false;
}

static u32 guest_access_size(u32 address, u32 remaining) {
  if ((address & 3u) == 0 && remaining >= 4) {
    return 4;
  }
  if ((address & 1u) == 0 && remaining >= 2) {
    return 2;
  }
  return 1;
}

static bool read_guest(DebugServer* server, u32 address, u32 len, u8* out) {
  if (debug_state_region_lookup(address, nullptr, nullptr)) {
    return debug_state_read_address(server->state, address, len, out);
  }
  // Keep the guest's access width: device registers often latch or clear on a
  // 32-bit read and byte reads are not equivalent.
  for (u32 at = 0; at < len;) {
    u32 current = address + at;
    u32 access = guest_access_size(current, len - at);
    server->machine->bus.fault = false;
    if (access == 4) {
      u32 value = bus_read32(&server->machine->bus, current);
      mem_copy(out + at, &value, 4);
    } else if (access == 2) {
      u16 half = (u16)bus_read16(&server->machine->bus, current);
      mem_copy(out + at, &half, 2);
    } else {
      out[at] = (u8)bus_read8(&server->machine->bus, current);
    }
    at += access;
    if (server->machine->bus.fault) {
      server->machine->bus.fault = false;
      return false;
    }
  }
  return true;
}

static bool write_guest(DebugServer* server, u32 address, u32 len,
                        u8 const* data) {
  DebugRegionInfo const* region = nullptr;
  u32 region_offset = 0;
  if (debug_state_region_lookup(address, &region, &region_offset)) {
    if (!region->is_buffer) {
      return false;
    }
    u8* target = debug_state_region_buffer(server->state, *region);
    if (!target || region_offset + len > region->size) {
      return false;
    }
    mem_copy(target + region_offset, data, len);
    return true;
  }
  if (len > 0) {
    // A host-side write bypasses the guest flush contract; invalidate
    // cached and compiled blocks so changed words are revalidated, like
    // the sideload copy in slop_exe_load.
    server->machine->bus.code_generation++;
  }
  for (u32 at = 0; at < len;) {
    u32 current = address + at;
    u32 access = guest_access_size(current, len - at);
    server->machine->bus.fault = false;
    if (access == 4) {
      u32 value = 0;
      mem_copy(&value, data + at, 4);
      bus_write32(&server->machine->bus, current, value);
    } else if (access == 2) {
      u16 value = 0;
      mem_copy(&value, data + at, 2);
      bus_write16(&server->machine->bus, current, value);
    } else {
      bus_write8(&server->machine->bus, current, data[at]);
    }
    at += access;
    if (server->machine->bus.fault) {
      server->machine->bus.fault = false;
      return false;
    }
  }
  return true;
}

bool debug_server_write_memory(DebugServer* server, u32 address, u32 len,
                               u8 const* data) {
  return write_guest(server, address, len, data);
}

static u64 field_scalar_raw(DebugFieldView const& view) {
  u64 raw = 0;
  if (view.data && view.size <= sizeof(raw)) {
    mem_copy(&raw, view.data, view.size);
  }
  return raw;
}

static void append_field_value(TextBuffer* text, DebugFieldView const& view) {
  if (view.kind == DebugFieldKind::Excluded) {
    text_appendf(text, " %s excluded=%s", view.path,
                 view.exclusion ? view.exclusion : "?");
    return;
  }
  if (view.kind == DebugFieldKind::Child) {
    text_appendf(text, " %s child=%s", view.path,
                 debug_subsystem_name(view.child).data);
    return;
  }
  if (view.kind == DebugFieldKind::Struct ||
      view.kind == DebugFieldKind::ArrayOfStruct) {
    text_appendf(text, " %s offset=%u size=%u kind=struct count=%u", view.path,
                 view.offset, view.size, view.count);
  } else if (view.kind == DebugFieldKind::Array) {
    text_appendf(text, " %s offset=%u size=%u kind=array count=%u", view.path,
                 view.offset, view.size, view.count);
  } else {
    u64 raw = field_scalar_raw(view);
    text_appendf(text, " %s offset=%u size=%u value=0x%llX", view.path,
                 view.offset, view.size, (unsigned long long)raw);
    if (view.decoder != DebugDecoder::None && view.data) {
      debug_state_decode(
          view.decoder, (u32)raw,
          [](void* ctx, Str name, Str value) {
            TextBuffer* out = (TextBuffer*)ctx;
            text_appendf(out, " %s=%s", name.data ? name.data : "",
                         value.data ? value.data : "");
          },
          text);
    }
  }
  text_appendf(text, "\n");
}

static void field_visitor(void* ctx, DebugFieldView const& view) {
  append_field_value((TextBuffer*)ctx, view);
}

static void send_console(DebugServer* server, Str text) {
  iz offset = 0;
  while (offset < text.len) {
    iz chunk = text.len - offset;
    if (chunk > (iz)RSP_CONSOLE_CHUNK_BYTES) {
      chunk = (iz)RSP_CONSOLE_CHUNK_BYTES;
    }
    char payload[DEBUG_RSP_CONSOLE_PAYLOAD_MAX];
    payload[0] = 'O';
    iz hex_len = rsp_hex_encode(payload + 1, (iz)sizeof(payload) - 1,
                                text.data + offset, chunk);
    send_packet(server, payload, hex_len + 1);
    offset += chunk;
  }
}

static bool guest_disassemble(DebugServer* server, u32 pc, char* instruction,
                              iz cap, u32* word_out) {
  u8 bytes[4] = {};
  if (!read_guest(server, pc, 4, bytes)) {
    return false;
  }
  u32 word = (u32)bytes[0] | ((u32)bytes[1] << 8) | ((u32)bytes[2] << 16) |
             ((u32)bytes[3] << 24);
  if (word_out) {
    *word_out = word;
  }
  mips_disasm_word(pc, word, instruction, cap);
  return true;
}

static bool debug_category_from_name(Str name, DebugFieldCategory* out) {
  if (name == "guest") {
    *out = DebugFieldCategory::Guest;
    return true;
  }
  if (name == "emulator") {
    *out = DebugFieldCategory::Emulator;
    return true;
  }
  if (name == "host") {
    *out = DebugFieldCategory::Host;
    return true;
  }
  if (name == "excluded") {
    *out = DebugFieldCategory::Excluded;
    return true;
  }
  return false;
}

static void monitor_disas(DebugServer* server, TextBuffer* text, char** tokens,
                          iz token_count) {
  u32 address = server->machine->cpu.pc;
  if (token_count >= 2 &&
      !parse_u32_hex(tokens[1], &address)) {
    text_append(text, "invalid disassembly address\n");
    send_console(server, {text->data, text->len});
    send_ok(server);
    return;
  }
  u32 instructions = DEBUG_DISAS_DEFAULT_COUNT;
  if (token_count >= 3 && !parse_u32_auto(tokens[2], &instructions)) {
    text_append(text, "invalid instruction count\n");
    send_console(server, {text->data, text->len});
    send_ok(server);
    return;
  }
  if (instructions > DEBUG_DISAS_MAX_COUNT) {
    instructions = DEBUG_DISAS_MAX_COUNT;
  }
  for (u32 i = 0; i < instructions; i++) {
    u32 pc = address + i * 4u;
    u32 word = 0;
    char instruction[96] = {};
    if (!guest_disassemble(server, pc, instruction, (iz)sizeof(instruction),
                           &word)) {
      text_append(text, "unmapped\n");
      break;
    }
    text_appendf(text, "0x%08X: %08X  %s\n", pc, word, instruction);
  }
  send_console(server, {text->data, text->len});
  send_ok(server);
}

struct FieldQuery {
  char const* path = nullptr;
  u32 depth = 1;
  u32 limit = 0;
  DebugFieldCategory category = DebugFieldCategory::Count;
};

// Shared by the RSP monitor and agent `fields` command. `path_index` is the
// token position of the path when present; options follow it. Returns false on
// a missing option value or an invalid option value.
static bool parse_field_query(char** tokens, u32 token_count, u32 path_index,
                              FieldQuery* query) {
  *query = {};
  u32 start = path_index;
  if (start < token_count) {
    query->path = tokens[start++];
    if (str_find(str_from_cstr(query->path), ".") >= 0) {
      query->depth = 2;
    }
  }
  for (u32 i = start; i < token_count; i++) {
    char const* option = tokens[i];
    if (strcmp(option, "--depth") != 0 && strcmp(option, "--limit") != 0 &&
        strcmp(option, "--category") != 0) {
      continue;
    }
    if (i + 1 >= token_count) {
      return false;
    }
    char const* value = tokens[++i];
    if (strcmp(option, "--depth") == 0) {
      if (!parse_u32_auto(value, &query->depth)) {
        return false;
      }
    } else if (strcmp(option, "--limit") == 0) {
      if (!parse_u32_auto(value, &query->limit)) {
        return false;
      }
    } else if (!debug_category_from_name(str_from_cstr(value),
                                         &query->category)) {
      return false;
    }
  }
  return true;
}

static void monitor_fields(DebugServer* server, TextBuffer* text, char** tokens,
                           iz token_count) {
  u32 path_index =
      token_count > 0 && strcmp(tokens[0], "fields") == 0 ? 1u : 0u;
  FieldQuery query{};
  if (!parse_field_query(tokens, (u32)token_count, path_index, &query)) {
    send_console(server, "invalid fields option or value\n");
    send_ok(server);
    return;
  }
  if (!query.path) {
    send_console(server, "missing subsystem or path\n");
    send_ok(server);
    return;
  }
  debug_state_list(server->state, str_from_cstr(query.path), query.depth,
                   query.category, query.limit, field_visitor, text);
  send_console(server, {text->data, text->len});
  send_ok(server);
}

static void monitor_command(DebugServer* server, char* command,
                            iz command_len) {
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  if (command_len >= 2 && command[0] == '"' &&
      command[command_len - 1] == '"') {
    command++;
    command_len -= 2;
  }
  while (command_len > 0 && (command[command_len - 1] == ' ' ||
                             command[command_len - 1] == '\n')) {
    command_len--;
  }
  command[command_len] = 0;
  if (str_compare(str_from_cstr(command), "help") == 0) {
    text_appendf(
        &text,
        "commands: fields <path> [--depth N] [--limit N] [--category "
        "guest|emulator|host|excluded]\n"
        "          <subsystem> (machine, bus, cache, cpu, gpu, timers, dma, "
        "interrupts, spu, cdrom, mdec, sio0, disc, gte)\n"
        "          disas [ADDR] [COUNT] (defaults to the current PC, count <= "
        "%u)\n",
        AGENT_DISAS_MAX);
    send_console(server, {text.data, text.len});
    send_ok(server);
    return;
  }

  char* tokens[DEBUG_AGENT_MAX_TOKENS] = {};
  iz token_count =
      (iz)agent_tokenize(command, tokens, DEBUG_AGENT_MAX_TOKENS);
  if (token_count > 0 && str_compare(str_from_cstr(tokens[0]), "disas") == 0) {
    monitor_disas(server, &text, tokens, token_count);
    return;
  }
  monitor_fields(server, &text, tokens, token_count);
}

static char* find_byte(char* data, iz len, char target) {
  for (iz i = 0; i < len; i++) {
    if (data[i] == target) {
      return data + i;
    }
  }
  return nullptr;
}

static void encode_target_triple(char* out, iz cap) {
  rsp_hex_encode(out, cap, TARGET_TRIPLE, (iz)sizeof(TARGET_TRIPLE) - 1);
}

static char const* register_set_name(RegKind kind) {
  switch (kind) {
  case RegKind::Gpr:
    return "gpr";
  case RegKind::Cop0:
    return "cop0";
  case RegKind::GteData:
  case RegKind::GteCtrl:
    return "gte";
  case RegKind::Lo:
  case RegKind::Hi:
  case RegKind::Pc:
    return "cpu";
  }
  NOTREACHED();
}

static void set_rsp_run_state(DebugServer* server, bool single_step) {
  server->halted = false;
  server->single_step = single_step;
  server->skip_valid = false;
}

static void handle_packet(DebugServer* server, char* payload, iz len) {
  if (len == 0) {
    send_empty(server);
    return;
  }
  if (str_starts_with({payload, len}, "qSupported")) {
    static constexpr char SUPPORTED[] =
        "PacketSize=2000;qXfer:features:read+;QStartNoAckMode+;swbreak+;";
    send_packet(server, SUPPORTED, (iz)sizeof(SUPPORTED) - 1);
    return;
  }
  if (str_starts_with({payload, len}, "QStartNoAckMode")) {
    send_ok(server);
    server->no_ack = true;
    return;
  }
  if (str_starts_with({payload, len}, "qHostInfo")) {
    char triple_hex[64] = {};
    encode_target_triple(triple_hex, (iz)sizeof(triple_hex));
    char out[160];
    int n = std::snprintf(out, sizeof(out),
                          "arch:mipsel;triple:%s;endian:little;ptrsize:4;",
                          triple_hex);
    send_packet(server, out, n > 0 ? (iz)n : 0);
    return;
  }
  if (str_starts_with({payload, len}, "qProcessInfo")) {
    char triple_hex[64] = {};
    encode_target_triple(triple_hex, (iz)sizeof(triple_hex));
    char out[180];
    int n =
        std::snprintf(out, sizeof(out),
                      "pid:1;triple:%s;endian:little;ptrsize:4;", triple_hex);
    send_packet(server, out, n > 0 ? (iz)n : 0);
    return;
  }
  if (str_starts_with({payload, len}, QXFER_FEATURES_PREFIX)) {
    char* annex = payload + sizeof(QXFER_FEATURES_PREFIX) - 1;
    char* colon = strchr(annex, ':');
    if (!colon) {
      send_empty(server);
      return;
    }
    *colon = 0;
    char* range = colon + 1;
    char* comma = strchr(range, ',');
    if (!comma) {
      send_empty(server);
      return;
    }
    *comma = 0;
    if (str_compare(str_from_cstr(annex), "target.xml") != 0) {
      send_empty(server);
      return;
    }
    u32 offset = 0;
    u32 count = 0;
    if (!parse_hex_u32(range, (iz)strlen(range), &offset) ||
        !parse_hex_u32(comma + 1, (iz)strlen(comma + 1), &count)) {
      send_empty(server);
      return;
    }
    char chunk_data[RSP_PACKET_MAX];
    iz chunk = rsp_xfer_chunk(chunk_data, (iz)sizeof(chunk_data), server->xml,
                              (iz)server->xml_len, offset, count);
    send_packet(server, chunk_data, chunk);
    return;
  }
  if (str_starts_with({payload, len}, QREGISTER_INFO_PREFIX)) {
    iz prefix_len = (iz)sizeof(QREGISTER_INFO_PREFIX) - 1;
    u32 index = 0;
    if (!parse_hex_u32(payload + prefix_len, len - prefix_len, &index) ||
        index >= DEBUG_REG_COUNT) {
      send_empty(server);
      return;
    }
    RegDef const& reg = server->regs[index];
    char const* set = register_set_name(reg.kind);
    char out[256];
    int n = std::snprintf(
        out, sizeof(out),
        "name:%s;bitsize:32;offset:%u;encoding:uint;format:hex;set:%s;",
        reg.name, debug_server_register_offset(index), set);
    if (n > 0) {
      send_packet(server, out, (iz)n);
    }
    return;
  }
  if (str_starts_with({payload, len}, "qfThreadInfo")) {
    send_packet(server, "m1", 2);
    return;
  }
  if (str_starts_with({payload, len}, "qsThreadInfo")) {
    send_packet(server, "l", 1);
    return;
  }
  if (str_starts_with({payload, len}, "qC")) {
    send_packet(server, "QC1", 3);
    return;
  }
  if (str_starts_with({payload, len}, "qAttached")) {
    send_packet(server, "1", 1);
    return;
  }
  if (str_starts_with({payload, len}, "qOffsets")) {
    send_packet(server, QOFFSETS_RESPONSE, (iz)sizeof(QOFFSETS_RESPONSE) - 1);
    return;
  }
  if (str_starts_with({payload, len}, "qSymbol")) {
    send_ok(server);
    return;
  }
  if (str_starts_with({payload, len}, "qShlibInfoAddr") ||
      str_starts_with({payload, len}, "qTStatus")) {
    send_empty(server);
    return;
  }
  if (payload[0] == '?') {
    send_stop(server, RSP_SIGNAL_TRAP, false);
    return;
  }
  if (payload[0] == 'g') {
    char out[DEBUG_REG_COUNT * 8 + 1];
    iz at = 0;
    for (u32 i = 0; i < DEBUG_REG_COUNT; i++) {
      u32 value = read_reg(server, server->regs[i]);
      rsp_hex_encode(out + at, 8, &value, 4);
      at += 8;
    }
    send_packet(server, out, at);
    return;
  }
  if (payload[0] == 'G') {
    u8 values[DEBUG_REG_COUNT * 4];
    iz decoded = 0;
    if (!rsp_hex_decode(payload + 1, len - 1, values, (iz)sizeof(values),
                        &decoded) ||
        decoded != DEBUG_REG_COUNT * 4) {
      send_error(server);
      return;
    }
    for (u32 i = 0; i < DEBUG_REG_COUNT; i++) {
      u32 value = 0;
      mem_copy(&value, values + i * 4, 4);
      write_reg(server, server->regs[i], value);
    }
    send_ok(server);
    return;
  }
  if (payload[0] == 'p') {
    u32 index = 0;
    if (!parse_hex_u32(payload + 1, len - 1, &index) ||
        index >= DEBUG_REG_COUNT) {
      send_error(server);
      return;
    }
    u32 value = read_reg(server, server->regs[index]);
    char out[8];
    rsp_hex_encode(out, 8, &value, 4);
    send_packet(server, out, 8);
    return;
  }
  if (payload[0] == 'P') {
    char* equals = find_byte(payload + 1, len - 1, '=');
    if (!equals) {
      send_error(server);
      return;
    }
    u32 index = 0;
    if (!parse_hex_u32(payload + 1, (iz)(equals - (payload + 1)), &index) ||
        index >= DEBUG_REG_COUNT) {
      send_error(server);
      return;
    }
    u8 bytes[4] = {};
    iz decoded = 0;
    if (!rsp_hex_decode(equals + 1, (iz)(payload + len - equals - 1), bytes, 4,
                        &decoded) ||
        decoded != 4) {
      send_error(server);
      return;
    }
    u32 value = 0;
    mem_copy(&value, bytes, 4);
    write_reg(server, server->regs[index], value);
    send_ok(server);
    return;
  }
  if (payload[0] == 'm') {
    char* comma = find_byte(payload + 1, len - 1, ',');
    if (!comma) {
      send_error(server);
      return;
    }
    u32 address = 0;
    u32 count = 0;
    if (!parse_hex_u32(payload + 1, (iz)(comma - (payload + 1)), &address) ||
        !parse_hex_u32(comma + 1, (iz)(payload + len - comma - 1), &count) ||
        count > DEBUG_RSP_MEMORY_BLOCK_MAX) {
      send_error(server);
      return;
    }
    DebugRegionInfo const* region = nullptr;
    u32 region_offset = 0;
    if (debug_state_region_lookup(address, &region, &region_offset)) {
      u32 available = region->size - region_offset;
      if (count > available) {
        count = available;
      }
    }
    u8 bytes[DEBUG_RSP_MEMORY_BLOCK_MAX];
    if (!read_guest(server, address, count, bytes)) {
      send_error(server);
      return;
    }
    char out[DEBUG_RSP_MEMORY_BLOCK_MAX * 2 + 4];
    iz hex_len = rsp_hex_encode(out, (iz)sizeof(out), bytes, count);
    send_packet(server, out, hex_len);
    return;
  }
  if (payload[0] == 'M' || payload[0] == 'X') {
    char* comma = find_byte(payload + 1, len - 1, ',');
    if (!comma) {
      send_error(server);
      return;
    }
    u32 address = 0;
    u32 count = 0;
    char* colon = nullptr;
    if (!parse_hex_u32(payload + 1, (iz)(comma - (payload + 1)), &address)) {
      send_error(server);
      return;
    }
    colon = find_byte(comma + 1, (iz)(payload + len - comma - 1), ':');
    if (!colon || !parse_hex_u32(comma + 1, (iz)(colon - comma - 1), &count)) {
      send_error(server);
      return;
    }
    u8 bytes[DEBUG_RSP_MEMORY_BLOCK_MAX];
    if (count > (u32)sizeof(bytes)) {
      send_error(server);
      return;
    }
    if (payload[0] == 'M') {
      iz decoded = 0;
      if (!rsp_hex_decode(colon + 1, (iz)(payload + len - colon - 1), bytes,
                          (iz)sizeof(bytes), &decoded) ||
          decoded != count) {
        send_error(server);
        return;
      }
    } else {
      if ((iz)(payload + len - colon - 1) < (iz)count) {
        send_error(server);
        return;
      }
      mem_copy(bytes, colon + 1, count);
    }
    if (write_guest(server, address, count, bytes)) {
      send_ok(server);
    } else {
      send_error(server);
    }
    return;
  }
  if (payload[0] == 'Z' && len > 1 && payload[1] == '0') {
    char* first = find_byte(payload, len, ',');
    if (!first) {
      send_error(server);
      return;
    }
    char* second = find_byte(first + 1, (iz)(payload + len - first - 1), ',');
    u32 address = 0;
    if (!parse_hex_u32(first + 1,
                       (iz)(second ? second - first - 1
                                   : payload + len - first - 1),
                       &address)) {
      send_error(server);
      return;
    }
    if (breakpoint_add(server, address)) {
      send_ok(server);
    } else {
      send_error(server);
    }
    return;
  }
  if (payload[0] == 'z' && len > 1 && payload[1] == '0') {
    char* comma = find_byte(payload, len, ',');
    if (comma) {
      u32 address = 0;
      if (parse_hex_u32(comma + 1, (iz)(payload + len - comma - 1), &address)) {
        breakpoint_remove(server, address);
      }
    }
    send_ok(server);
    return;
  }
  if (payload[0] == 'c' || payload[0] == 'C') {
    set_rsp_run_state(server, false);
    return;
  }
  if (payload[0] == 's' || payload[0] == 'S') {
    set_rsp_run_state(server, true);
    return;
  }
  if (payload[0] == 'D') {
    send_ok(server);
    close_socket(&server->client);
    server->halted = server->wait;
    return;
  }
  if (payload[0] == 'k') {
    send_ok(server);
    close_socket(&server->client);
    server->halted = true;
    return;
  }
  if (str_starts_with({payload, len}, QRCMD_PREFIX)) {
    static constexpr iz PREFIX_LEN = (iz)sizeof(QRCMD_PREFIX) - 1;
    u8 command[DEBUG_AGENT_LINE_MAX] = {};
    iz decoded = 0;
    if (!rsp_hex_decode(payload + PREFIX_LEN, len - PREFIX_LEN, command,
                        (iz)sizeof(command) - 1, &decoded)) {
      send_error(server);
      return;
    }
    command[decoded] = 0;
    monitor_command(server, (char*)command, decoded);
    return;
  }
  send_empty(server);
}

DebugServer* debug_server_create(Arena* arena, Machine* machine,
                                 DebugServerConfig const& config) {
  CHECK(arena);
  CHECK(machine);
  DebugServer* server = push_struct(arena, DebugServer);
  server->machine = machine;
  if (!agent_parse_address(config.address, server->host,
                           (iz)sizeof(server->host), &server->port)) {
    LOG_ERROR(Host, "invalid debug address: {}", config.address);
    return nullptr;
  }
  server->state = debug_state_create(arena, machine);
  machine->debug_trace = debug_trace_callback;
  machine->debug_trace_ctx = server;
  server->listener = OS_SOCKET_INVALID;
  server->client = OS_SOCKET_INVALID;
  server->wait = config.wait;
  server->json = config.json;
  server->halted = config.wait;
  init_registers(server);
  build_xml(server);
  return server;
}

bool debug_server_start(DebugServer* server) {
  CHECK(server);
  if (!os_socket_init()) {
    LOG_ERROR(Host, "debug socket initialization failed");
    return false;
  }
  server->listener =
      os_socket_listen(server->host, server->port, &server->bound_port);
  if (server->listener == OS_SOCKET_INVALID) {
    LOG_ERROR(Host, "debug could not listen on {}:{}", server->host,
              server->port);
    return false;
  }
  if (server->json) {
    // Machine-readable readiness line for agent tooling; not a log record.
    std::println(
        "{{\"event\":\"debug-ready\",\"transport\":\"json\",\"port\":{}}}",
        server->bound_port);
  } else {
    LOG_INFO(Host, "debug listening on {}:{}", server->host,
             server->bound_port);
    if (server->wait) {
      LOG_INFO(Host, "debug waiting for a client");
    }
  }
  std::fflush(stdout);
  return true;
}

void debug_server_destroy(DebugServer* server) {
  if (!server) {
    return;
  }
  close_socket(&server->client);
  close_socket(&server->listener);
  if (server->machine->debug_trace_ctx == server) {
    server->machine->debug_trace = nullptr;
    server->machine->debug_trace_ctx = nullptr;
  }
}

bool debug_server_arm_entry(DebugServer* server, u32 entry) {
  CHECK(server);
  if (!breakpoint_add(server, entry)) {
    LOG_ERROR(Host, "could not arm entry breakpoint at {:08x}", entry);
    return false;
  }
  return true;
}

void debug_server_arm_ram_entry(DebugServer* server) {
  CHECK(server);
  server->ram_entry_armed = true;
}

bool debug_server_has_client(DebugServer const* server) {
  DCHECK(server);
  return server->client != OS_SOCKET_INVALID;
}

// One non-blocking poll while the machine runs with nothing attached. It never
// waits, accepts a pending connection, and clears a halt that a departed client
// left behind: an unattached server must not pace the machine, and a blocking
// accept here costs a whole field per call.
void debug_server_poll_idle(DebugServer* server) {
  DCHECK(server);
  if (server->client != OS_SOCKET_INVALID) {
    return;
  }
  OsSocket client = os_socket_accept(server->listener, 0);
  if (client != OS_SOCKET_INVALID) {
    reset_client_state(server);
    server->client = client;
    server->had_client = true;
    server->halted = true;
    return;
  }
  if (server->halted && server->had_client && !server->wait) {
    server->halted = false;
  }
}

bool debug_server_requires_control(DebugServer const* server) {
  DCHECK(server);
  if (server->wait) {
    return true;
  }
  if (server->ram_entry_armed) {
    return true;
  }
  if (!server->had_client) {
    for (u32 i = 0; i < DEBUG_MAX_BREAKPOINTS; i++) {
      if (server->breakpoints[i].used) {
        return true;
      }
    }
  }
  return false;
}

u32 debug_server_register_count() { return DEBUG_REG_COUNT; }

char const* debug_server_register_name(DebugServer const* server, u32 index) {
  CHECK(server);
  return index < DEBUG_REG_COUNT ? server->regs[index].name : nullptr;
}

u32 debug_server_register_offset(u32 index) {
  return index < DEBUG_REG_COUNT ? index * 4u : DEBUG_REG_INVALID_OFFSET;
}

char const* debug_server_target_xml(DebugServer const* server, u32* len) {
  CHECK(server);
  if (len) {
    *len = server->xml_len;
  }
  return server->xml;
}

static void agent_send(DebugServer* server, Str text) {
  if (server->client == OS_SOCKET_INVALID) {
    return;
  }
  if (send_all(server, text.data, text.len)) {
    send_all(server, "\n", 1);
  }
}

static void agent_error(DebugServer* server, char const* code,
                        char const* message, char const* hint);

static void agent_send_text(DebugServer* server, TextBuffer* text) {
  if (text->truncated) {
    char message[96];
    std::snprintf(message, sizeof(message),
                  "response exceeded the %d-byte limit",
                  (int)DEBUG_RESPONSE_TEXT_MAX - 1);
    char const* hint = "reduce depth, count, or --limit";
    if (server->agent_command &&
        strcmp(server->agent_command, "vram") == 0) {
      hint = "request a smaller vram rect";
    } else if (server->agent_command &&
               strcmp(server->agent_command, "trace") == 0) {
      hint = "reduce --limit or narrow --region";
    }
    agent_error(server, "response_too_large", message, hint);
    return;
  }
  agent_send(server, {text->data, text->len});
}

static void agent_ok(DebugServer* server) {
  iz len = agent_ok_json(server->text, (iz)sizeof(server->text));
  agent_send(server, {server->text, len});
}

static void agent_error(DebugServer* server, char const* code,
                        char const* message, char const* hint) {
  iz len = agent_error_json(server->text, (iz)sizeof(server->text), code,
                            message, hint);
  agent_send(server, {server->text, len});
}

enum class AgentLineStatus : u8 { Timeout, Ok, TooLong };

static AgentLineStatus agent_read_line(DebugServer* server, u32 timeout_ms,
                                       char* line, iz cap) {
  iz at = 0;
  bool too_long = server->agent_line_too_long;
  if (server->agent_line_len > 0) {
    at = server->agent_line_len;
    mem_copy(line, server->agent_line, at);
  }
  for (;;) {
    char c = 0;
    if (!read_byte(server, &c, timeout_ms)) {
      server->agent_line_len = too_long ? 0 : at;
      server->agent_line_too_long = too_long;
      if (at > 0 && !too_long) {
        mem_copy(server->agent_line, line, at);
      }
      return AgentLineStatus::Timeout;
    }
    if (c == '\n') {
      server->agent_line_len = 0;
      server->agent_line_too_long = false;
      line[at] = 0;
      return too_long ? AgentLineStatus::TooLong : AgentLineStatus::Ok;
    }
    if (c == '\r' || too_long) {
      continue;
    }
    if (at < cap - 1) {
      line[at++] = c;
    } else {
      too_long = true;
      at = 0;
    }
  }
}

struct AgentFieldJson {
  TextBuffer* text;
  bool first;
};

static char const* agent_category_name(DebugFieldCategory category) {
  switch (category) {
  case DebugFieldCategory::Guest:
    return "guest";
  case DebugFieldCategory::Emulator:
    return "emulator";
  case DebugFieldCategory::Host:
    return "host";
  case DebugFieldCategory::Excluded:
    return "excluded";
  default:
    return "all";
  }
}

static void agent_field_visitor(void* ctx, DebugFieldView const& view) {
  AgentFieldJson* json = (AgentFieldJson*)ctx;
  if (!json->first) {
    text_append(json->text, ",");
  }
  json->first = false;
  text_appendf(json->text,
               "{\"path\":\"%s\",\"offset\":%u,\"size\":%u,\"count\":%u,"
               "\"category\":\"%s\",\"kind\":",
               view.path, view.offset, view.size, view.count,
               agent_category_name(view.category));
  switch (view.kind) {
  case DebugFieldKind::Excluded:
    text_appendf(json->text, "\"excluded\",\"reason\":\"%s\"}",
                 view.exclusion ? view.exclusion : "");
    return;
  case DebugFieldKind::Child:
    text_appendf(json->text, "\"child\",\"child\":\"%s\"}",
                 debug_subsystem_name(view.child).data);
    return;
  case DebugFieldKind::Struct:
  case DebugFieldKind::ArrayOfStruct:
    text_append(json->text, "\"struct\"");
    break;
  case DebugFieldKind::Array:
    text_append(json->text, "\"array\"");
    break;
  case DebugFieldKind::Scalar:
    text_append(json->text, "\"scalar\"");
    break;
  }
  if (view.data && view.size <= sizeof(u64) &&
      view.kind == DebugFieldKind::Scalar) {
    u64 raw = field_scalar_raw(view);
    text_appendf(json->text, ",\"value\":\"0x%llX\"", (unsigned long long)raw);
    if (view.decoder != DebugDecoder::None) {
      char decoded[256] = {};
      TextBuffer decoded_text = {decoded, (iz)sizeof(decoded), 0};
      debug_state_decode(
          view.decoder, (u32)raw,
          [](void* ctx2, Str name, Str value) {
            TextBuffer* out = (TextBuffer*)ctx2;
            if (out->len > 0) {
              text_append(out, ";");
            }
            text_append(out, name);
            text_append(out, "=");
            text_append(out, value);
          },
          &decoded_text);
      text_appendf(json->text, ",\"decoded\":\"%s\"", decoded_text.data);
    }
  }
  text_append(json->text, "}");
}

static char const* agent_abi_name(u32 index) {
  static constexpr char const* NAMES[] = {
      "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",
      "t3",   "t4", "t5", "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5",
      "s6",   "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra",
  };
  static_assert(countof(NAMES) == (iz)DEBUG_GPR_COUNT);
  return index < DEBUG_GPR_COUNT ? NAMES[index] : "r";
}

static void agent_stop(DebugServer* server, char const* reason,
                       u32 breakpoint_id) {
  u64 elapsed = server->machine->cpu.cycles_total - server->agent_start_cycles;
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_appendf(&text,
               "{\"ok\":true,\"proto\":1,\"stop\":{\"reason\":\"%s\","
               "\"pc\":\"0x%08X\",\"cycles_run\":%llu,\"frames\":%u",
               reason, server->machine->cpu.pc, (unsigned long long)elapsed,
               server->agent_frames_run);
  if (breakpoint_id != 0) {
    text_appendf(&text, ",\"breakpoint\":%u", breakpoint_id);
  }
  text_append(&text, "}}");
  agent_send_text(server, &text);
  server->halted = true;
  server->agent_step_remaining = 0;
  server->agent_cycles_remaining = 0;
  server->agent_frames_remaining = 0;
  server->agent_run_to_valid = false;
  server->agent_timeout_ns = 0;
}

struct AgentFieldCount {
  u32 count;
};

static void agent_count_visitor(void* ctx, DebugFieldView const&) {
  ((AgentFieldCount*)ctx)->count++;
}

static void agent_fields(DebugServer* server, char const* path, u32 depth,
                         DebugFieldCategory category, u32 limit) {
  AgentFieldCount probe = {};
  debug_state_list(server->state, str_from_cstr(path), 1,
                   DebugFieldCategory::Count, 1, agent_count_visitor, &probe);
  if (probe.count == 0) {
    agent_error(server, "path_not_found", "no field matches that path",
                "use fields <subsystem> to list paths");
    return;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"path\":");
  text_append_json_string(&text, path);
  text_append(&text, ",\"fields\":[");
  AgentFieldJson json = {&text, true};
  debug_state_list(server->state, str_from_cstr(path), depth, category,
                   limit ? limit : DEBUG_FIELD_DEFAULT_LIMIT,
                   agent_field_visitor, &json);
  text_append(&text, "]}");
  agent_send_text(server, &text);
}

static bool agent_scalar(DebugState* state, char const* path, u32* out) {
  DebugFieldView view = {};
  if (!debug_state_get(state, str_from_cstr(path), &view) || !view.data) {
    return false;
  }
  u32 value = 0;
  mem_copy(&value, view.data, view.size < 4 ? view.size : 4);
  *out = value;
  return true;
}

static u32 agent_spu_voice_value(DebugState* state, u32 voice,
                                 char const* field) {
  char path[96] = {};
  std::snprintf(path, sizeof(path), "spu.voice[%u].%s", voice, field);
  u32 value = 0;
  agent_scalar(state, path, &value);
  return value;
}

static void agent_spu_summary(DebugServer* server) {
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"path\":\"spu\",\"fields\":[");
  AgentFieldJson json = {&text, true};
  debug_state_list(server->state, "spu", 1, DebugFieldCategory::Count,
                   DEBUG_FIELD_DEFAULT_LIMIT, agent_field_visitor, &json);
  text_append(&text, "],\"voices\":[");
  for (u32 voice = 0; voice < (u32)SPU_VOICE_COUNT; voice++) {
    u32 pitch = agent_spu_voice_value(server->state, voice, "pitch_reg");
    u32 start = agent_spu_voice_value(server->state, voice, "start_address");
    u32 adsr1 = agent_spu_voice_value(server->state, voice, "adsr1_reg");
    u32 adsr2 = agent_spu_voice_value(server->state, voice, "adsr2_reg");
    u32 env_level = agent_spu_voice_value(server->state, voice, "env_level");
    u32 env_phase = agent_spu_voice_value(server->state, voice, "env_phase");
    u32 playing = agent_spu_voice_value(server->state, voice, "playing");
    u32 kon = agent_spu_voice_value(server->state, voice, "kon_pending");
    u32 kof = agent_spu_voice_value(server->state, voice, "kof_pending");
    text_appendf(
        &text,
        "%s{\"index\":%u,\"pitch_reg\":\"0x%04X\",\"start_address\":\"0x%04X\","
        "\"adsr1_reg\":\"0x%04X\",\"adsr2_reg\":\"0x%04X\","
        "\"env_level\":\"0x%04X\",\"env_phase\":%u,\"playing\":%u,"
        "\"kon_pending\":%u,\"kof_pending\":%u}",
        voice ? "," : "", voice, pitch, start, adsr1, adsr2, env_level,
        env_phase, playing, kon, kof);
  }
  text_append(&text, "]}");
  agent_send_text(server, &text);
}

static u32 agent_snapshot_find(DebugServer* server, char const* name) {
  for (u32 i = 0; i < DEBUG_SNAPSHOT_SLOTS; i++) {
    if (strcmp(server->snapshot_names[i], name) == 0) {
      return i;
    }
  }
  return DEBUG_SNAPSHOT_SLOTS;
}

static void agent_snapshot_save(DebugServer* server, char const* name) {
  if (name[0] == '\0' ||
      std::strlen(name) >= sizeof(server->snapshot_names[0])) {
    agent_error(server, "bad_request", "snapshot name is empty or too long",
                "");
    return;
  }
  u32 slot = agent_snapshot_find(server, name);
  if (slot >= DEBUG_SNAPSHOT_SLOTS) {
    for (u32 i = 0; i < DEBUG_SNAPSHOT_SLOTS; i++) {
      if (!server->snapshot_names[i][0]) {
        slot = i;
        break;
      }
    }
  }
  if (slot >= DEBUG_SNAPSHOT_SLOTS) {
    agent_error(server, "snapshot_limit", "all snapshot slots are in use",
                "drop one first");
    return;
  }
  u32 mask = ((u32)1 << (u32)DebugSubsystem::Count) - 1u;
  if (!debug_state_snapshot_save(server->state, slot, mask)) {
    agent_error(server, "snapshot_failed", "could not capture snapshot", "");
    return;
  }
  std::snprintf(server->snapshot_names[slot],
                sizeof(server->snapshot_names[slot]), "%s", name);
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"snapshot\":{\"name\":");
  text_append_json_string(&text, name);
  text_appendf(&text, ",\"slot\":%u}}", slot);
  agent_send_text(server, &text);
}

static void agent_snapshot_list(DebugServer* server) {
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"snapshots\":[");
  bool first = true;
  for (u32 i = 0; i < DEBUG_SNAPSHOT_SLOTS; i++) {
    if (!server->snapshot_names[i][0]) {
      continue;
    }
    if (!first) {
      text_append(&text, ",");
    }
    first = false;
    text_append(&text, "{\"name\":");
    text_append_json_string(&text, server->snapshot_names[i]);
    text_appendf(&text, ",\"slot\":%u}", i);
  }
  text_append(&text, "]}");
  agent_send_text(server, &text);
}

static void agent_snapshot_drop(DebugServer* server, char const* name) {
  u32 slot = agent_snapshot_find(server, name);
  if (slot < DEBUG_SNAPSHOT_SLOTS) {
    server->snapshot_names[slot][0] = 0;
    agent_ok(server);
    return;
  }
  agent_error(server, "snapshot_missing", "no snapshot with that name", "");
}

struct AgentDiffJson {
  TextBuffer* text;
  bool first;
};

static void agent_append_diff_hex(TextBuffer* text, u8 const* data, u32 size) {
  static constexpr char HEX_DIGITS[] = "0123456789ABCDEF";
  char hex[AGENT_DIFF_HEX_MAX_BYTES * 2];
  u32 hex_len = 0;
  for (u32 i = 0; i < size && i < AGENT_DIFF_HEX_MAX_BYTES; i++) {
    u8 value = data[i];
    hex[hex_len++] = HEX_DIGITS[value >> 4];
    hex[hex_len++] = HEX_DIGITS[value & 15u];
  }
  text_append(text, {hex, (iz)hex_len});
}

static void agent_diff_visitor(void* ctx, DebugDiffView const& view) {
  AgentDiffJson* json = (AgentDiffJson*)ctx;
  if (!json->first) {
    text_append(json->text, ",");
  }
  json->first = false;
  text_appendf(json->text,
               "{\"path\":\"%s\",\"offset\":%u,\"size\":%u,\"before\":\"",
               view.path, view.offset, view.size);
  agent_append_diff_hex(json->text, view.before, view.size);
  text_append(json->text, "\",\"after\":\"");
  agent_append_diff_hex(json->text, view.after, view.size);
  text_append(json->text, "\"}");
}

static void agent_diff(DebugServer* server, char const* before_name,
                       char const* after_name) {
  DebugSnapshot const* before = nullptr;
  DebugSnapshot const* after = nullptr;
  for (u32 i = 0; i < DEBUG_SNAPSHOT_SLOTS; i++) {
    if (strcmp(server->snapshot_names[i], before_name) == 0) {
      before = debug_state_snapshot_get(server->state, i);
    }
    if (strcmp(server->snapshot_names[i], after_name) == 0) {
      after = debug_state_snapshot_get(server->state, i);
    }
  }
  if (!before || !after) {
    agent_error(server, "snapshot_missing", "both snapshot names must exist",
                "");
    return;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"diff\":[");
  AgentDiffJson json = {&text, true};
  if (!debug_state_diff(before, after, agent_diff_visitor, &json)) {
    agent_error(server, "snapshot_mismatch",
                "snapshots have different tags or masks", "");
    return;
  }
  text_append(&text, "]}");
  agent_send_text(server, &text);
}

static void agent_send_built(DebugServer* server, iz (*build)(char*, iz)) {
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  iz len = build(text.data, text.cap);
  text.len = len < text.cap ? len : text.cap - 1;
  text.truncated = len >= text.cap;
  agent_send_text(server, &text);
}

static void agent_help(DebugServer* server) {
  agent_send_built(server, agent_help_json);
}

static void agent_schema(DebugServer* server) {
  agent_send_built(server, agent_schema_json);
}

static void agent_cmd_state(DebugServer* server, char const*, char** tokens,
                            u32 count) {
  if (count >= 3 && strcmp(tokens[1], "--subsystem") == 0) {
    agent_fields(server, tokens[2], 1, DebugFieldCategory::Count,
                 DEBUG_FIELD_DEFAULT_LIMIT);
    return;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_appendf(&text,
               "{\"ok\":true,\"proto\":1,\"halted\":%s,\"pc\":\"0x%08X\","
               "\"cycles\":%llu,\"frame\":%u,\"scanline\":%u,"
               "\"gpu_status\":\"0x%08X\",\"irq\":{\"stat\":\"0x%08X\","
               "\"mask\":\"0x%08X\"}}",
               server->halted ? "true" : "false", server->machine->cpu.pc,
               (unsigned long long)server->machine->cpu.cycles_total,
               server->machine->gpu.field_index, server->machine->gpu.scanline,
               server->machine->gpu.status, server->machine->interrupts.status,
               server->machine->interrupts.mask);
  agent_send_text(server, &text);
}

static void agent_cmd_regs(DebugServer* server, char const*, char** tokens,
                           u32 count) {
  bool full = false;
  for (u32 i = 1; i < count; i++) {
    if (strcmp(tokens[i], "--full") == 0) {
      full = true;
    }
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_appendf(&text, "{\"ok\":true,\"proto\":1,\"pc\":\"0x%08X\",\"regs\":{",
               server->machine->cpu.pc);
  for (u32 i = 0; i < DEBUG_GPR_COUNT; i++) {
    text_appendf(&text, "%s\"%s\":\"0x%08X\",\"r%u\":\"0x%08X\"", i ? "," : "",
                 agent_abi_name(i), server->machine->cpu.gpr[i], i,
                 server->machine->cpu.gpr[i]);
  }
  text_append(&text, "},\"gpr\":[");
  for (u32 i = 0; i < DEBUG_GPR_COUNT; i++) {
    text_appendf(&text, "%s\"0x%08X\"", i ? "," : "",
                 server->machine->cpu.gpr[i]);
  }
  text_append(&text, "],\"cop0\":{");
  text_appendf(&text,
               "\"sr\":\"0x%08X\",\"badvaddr\":\"0x%08X\","
               "\"cause\":\"0x%08X\",\"epc\":\"0x%08X\",\"prid\":\"0x%08X\"",
               server->machine->cpu.cop0[COP0_SR],
               server->machine->cpu.cop0[COP0_BADVADDR],
               server->machine->cpu.cop0[COP0_CAUSE],
               server->machine->cpu.cop0[COP0_EPC],
               server->machine->cpu.cop0[COP0_PRID]);
  if (full) {
    text_append(&text, "},\"gte\":{");
    for (u32 i = 0; i < DEBUG_GTE_DATA_COUNT; i++) {
      text_appendf(&text, "%s\"data%u\":\"0x%08X\"", i ? "," : "", i,
                   gte_read_data(&server->machine->cpu.gte, i));
    }
    for (u32 i = 0; i < DEBUG_GTE_CTRL_COUNT; i++) {
      text_appendf(&text, ",\"ctrl%u\":\"0x%08X\"", i,
                   gte_read_control(&server->machine->cpu.gte, i));
    }
  }
  text_append(&text, "}}");
  agent_send_text(server, &text);
}

static void agent_read_file(DebugServer* server, u32 address, u32 length,
                            char const* path) {
  if (length == 0) {
    agent_error(server, "bad_request", "read needs a nonzero length",
                "request at least one byte");
    return;
  }
  if (length > DEBUG_FILE_READ_MAX) {
    char message[96];
    std::snprintf(message, sizeof(message), "file reads are limited to %u bytes",
                  DEBUG_FILE_READ_MAX);
    agent_error(server, "read_too_large", message,
                "split the range into smaller requests");
    return;
  }
  FILE* file = std::fopen(path, "wb");
  if (!file) {
    agent_error(server, "file_error", "could not open the output file", "");
    return;
  }
  bool guest_ok = true;
  bool write_ok = true;
  {
    DEFER({ std::fclose(file); });
    u8 chunk[DEBUG_FILE_CHUNK_BYTES];
    for (u32 done = 0; done < length;) {
      u32 amount = length - done;
      if (amount > (u32)sizeof(chunk)) {
        amount = (u32)sizeof(chunk);
      }
      if (!read_guest(server, address + done, amount, chunk)) {
        guest_ok = false;
        break;
      }
      if (std::fwrite(chunk, 1, amount, file) != amount) {
        write_ok = false;
        break;
      }
      done += amount;
    }
  }
  if (!guest_ok) {
    std::remove(path);
    agent_error(server, "address_unmapped", "read failed for that address", "");
    return;
  }
  if (!write_ok) {
    std::remove(path);
    agent_error(server, "file_error", "could not write the output file", "");
    return;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_appendf(&text,
               "{\"ok\":true,\"proto\":1,\"addr\":\"0x%08X\",\"len\":%u,"
               "\"file\":",
               address, length);
  text_append_json_string(&text, path);
  text_append(&text, "}");
  agent_send_text(server, &text);
}

static void agent_read_inline(DebugServer* server, u32 address, u32 length) {
  if (length > DEBUG_INLINE_READ_MAX) {
    char message[96];
    std::snprintf(message, sizeof(message),
                  "inline reads are limited to %u bytes",
                  DEBUG_INLINE_READ_MAX);
    agent_error(server, "read_too_large", message,
                "add --file PATH or use a smaller count");
    return;
  }
  u8 bytes[DEBUG_INLINE_READ_MAX];
  if (!read_guest(server, address, length, bytes)) {
    agent_error(server, "address_unmapped", "read failed for that address", "");
    return;
  }
  char hex[DEBUG_INLINE_READ_MAX * 2] = {};
  rsp_hex_encode(hex, (iz)sizeof(hex), bytes, length);
  // psx-spx I/O port range; reads can latch or clear registers.
  bool io = address >= DEBUG_IO_PORT_BASE && address < DEBUG_IO_PORT_END;
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_appendf(&text,
               "{\"ok\":true,\"proto\":1,\"addr\":\"0x%08X\",\"len\":%u,"
               "\"data\":\"%s\"%s}",
               address, length, hex,
               io ? ",\"warning\":\"io read has side effects\"" : "");
  agent_send_text(server, &text);
}

static void agent_cmd_read(DebugServer* server, char const*, char** tokens,
                           u32 count) {
  if (count < 2) {
    agent_error(server, "bad_request", "read needs an address", "");
    return;
  }
  u32 address = 0;
  if (!parse_u32_hex(tokens[1], &address)) {
    agent_error(server, "bad_hex", "invalid address", "use read 0x80010000");
    return;
  }
  u32 length = DEBUG_READ_DEFAULT_LENGTH;
  if (count >= 3 && !parse_u32_auto(tokens[2], &length)) {
    agent_error(server, "bad_request", "invalid read length", "");
    return;
  }
  char const* path = nullptr;
  for (u32 i = 3; i < count; i++) {
    if (strcmp(tokens[i], "--file") == 0) {
      if (i + 1 >= count) {
        agent_error(server, "bad_request", "--file requires a path", "");
        return;
      }
      path = tokens[++i];
    }
  }
  if (path) {
    agent_read_file(server, address, length, path);
    return;
  }
  agent_read_inline(server, address, length);
}

static void agent_cmd_write(DebugServer* server, char const*, char** tokens,
                            u32 count) {
  if (count < 3) {
    agent_error(server, "bad_request", "write needs an address and hex bytes",
                "");
    return;
  }
  u32 address = 0;
  if (!parse_u32_hex(tokens[1], &address)) {
    agent_error(server, "bad_hex", "invalid address", "");
    return;
  }
  u8 bytes[DEBUG_WRITE_MAX_BYTES];
  iz length = 0;
  if (!rsp_hex_decode(tokens[2], (iz)strlen(tokens[2]), bytes,
                      (iz)sizeof(bytes), &length)) {
    agent_error(server, "bad_hex", "invalid hex byte string", "");
    return;
  }
  if (!write_guest(server, address, (u32)length, bytes)) {
    agent_error(server, "write_failed", "write failed or target is read-only",
                "");
    return;
  }
  agent_ok(server);
}

static void agent_cmd_fields(DebugServer* server, char const*, char** tokens,
                             u32 count) {
  if (count < 2) {
    agent_error(server, "bad_request", "fields needs a path", "");
    return;
  }
  FieldQuery query{};
  if (!parse_field_query(tokens, count, 1, &query)) {
    agent_error(server, "bad_request", "invalid fields option or value",
                "use --depth N, --limit N, or --category "
                "guest|emulator|host|excluded");
    return;
  }
  agent_fields(server, query.path, query.depth, query.category, query.limit);
}

static void agent_append_breakpoint_json(TextBuffer* text, u32 id, u32 pc,
                                         u32 hits) {
  text_appendf(text,
               "{\"id\":%u,\"addr\":\"0x%08X\",\"hits\":%u,"
               "\"enabled\":true}",
               id, pc, hits);
}

static void agent_cmd_bp(DebugServer* server, char const*, char** tokens,
                         u32 count) {
  if (count >= 3 && strcmp(tokens[1], "add") == 0) {
    u32 address = 0;
    if (!parse_u32_hex(tokens[2], &address)) {
      agent_error(server, "bad_hex", "invalid breakpoint address", "");
      return;
    }
    Breakpoint* entry = breakpoint_add(server, address);
    if (!entry) {
      agent_error(server, "breakpoint_limit", "breakpoint table is full", "");
      return;
    }
    TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
    text_append(&text, "{\"ok\":true,\"proto\":1,\"breakpoint\":");
    agent_append_breakpoint_json(&text, entry->id, address, entry->hits);
    text_append(&text, "}");
    agent_send_text(server, &text);
    return;
  }
  if (count >= 3 && strcmp(tokens[1], "del") == 0) {
    u32 id = 0;
    if (!parse_u32_auto(tokens[2], &id)) {
      agent_error(server, "bad_request", "invalid breakpoint id", "");
      return;
    }
    if (breakpoint_remove_id(server, id)) {
      agent_ok(server);
    } else {
      agent_error(server, "breakpoint_missing", "no breakpoint with that id",
                  "");
    }
    return;
  }
  if (count >= 2 && strcmp(tokens[1], "list") == 0) {
    TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
    text_append(&text, "{\"ok\":true,\"proto\":1,\"breakpoints\":[");
    bool first = true;
    for (u32 i = 0; i < DEBUG_MAX_BREAKPOINTS; i++) {
      Breakpoint const& breakpoint = server->breakpoints[i];
      if (!breakpoint.used) {
        continue;
      }
      if (!first) {
        text_append(&text, ",");
      }
      first = false;
      agent_append_breakpoint_json(&text, breakpoint.id, breakpoint.pc,
                                   breakpoint.hits);
    }
    text_append(&text, "]}");
    agent_send_text(server, &text);
    return;
  }
  agent_error(server, "bad_request", "use bp add/del/list", "");
}

static void agent_begin_run(DebugServer* server) {
  server->agent_start_ns = os_time_ns();
  server->agent_start_cycles = server->machine->cpu.cycles_total;
  server->agent_last_cycles = server->agent_start_cycles;
  server->agent_frames_run = 0;
  server->halted = false;
}

static void agent_cmd_step(DebugServer* server, char const*, char** tokens,
                           u32 count) {
  u32 steps = 1;
  if (count >= 2 && !parse_u32_auto(tokens[1], &steps)) {
    agent_error(server, "bad_request", "invalid step count", "");
    return;
  }
  server->agent_step_remaining = steps ? steps : 1;
  server->agent_cycles_remaining = 0;
  server->agent_frames_remaining = 0;
  server->agent_run_to_valid = false;
  server->agent_timeout_ns = 0;
  agent_begin_run(server);
}

static void agent_cmd_run(DebugServer* server, char const* command,
                          char** tokens, u32 count) {
  u32 max_cycles = AGENT_DEFAULT_MAX_CYCLES;
  u32 max_frames = AGENT_DEFAULT_MAX_FRAMES;
  u32 timeout_ms = AGENT_DEFAULT_TIMEOUT_MS;
  u32 run_to = 0;
  bool run_to_valid = false;
  u32 start = 1;
  if (strcmp(command, "run-to") == 0) {
    if (count < 2) {
      agent_error(server, "bad_request", "run-to needs an address",
                  "use run-to 0x80011C18");
      return;
    }
    if (!parse_u32_hex(tokens[1], &run_to)) {
      agent_error(server, "bad_hex", "invalid run-to address", "");
      return;
    }
    run_to_valid = true;
    start = 2;
  }
  for (u32 i = start; i < count; i++) {
    char const* option = tokens[i];
    if (strcmp(option, "--max-cycles") != 0 &&
        strcmp(option, "--max-frames") != 0 &&
        strcmp(option, "--timeout-ms") != 0) {
      continue;
    }
    if (i + 1 >= count) {
      agent_error(server, "bad_request", "missing value for run option", "");
      return;
    }
    u32* target = strcmp(option, "--max-cycles") == 0
                      ? &max_cycles
                      : (strcmp(option, "--max-frames") == 0 ? &max_frames
                                                             : &timeout_ms);
    if (!parse_u32_auto(tokens[++i], target)) {
      agent_error(server, "bad_request", "invalid value for run option", "");
      return;
    }
  }
  server->agent_step_remaining = 0;
  server->agent_cycles_remaining = max_cycles;
  server->agent_frames_remaining = max_frames;
  server->agent_run_to_pc = run_to;
  server->agent_run_to_valid = run_to_valid;
  server->agent_timeout_ns = (u64)timeout_ms * AGENT_NS_PER_MS;
  agent_begin_run(server);
}

static void agent_cmd_snapshot(DebugServer* server, char const*, char** tokens,
                               u32 count) {
  if (count >= 3 && strcmp(tokens[1], "save") == 0) {
    agent_snapshot_save(server, tokens[2]);
  } else if (count >= 2 && strcmp(tokens[1], "list") == 0) {
    agent_snapshot_list(server);
  } else if (count >= 3 && strcmp(tokens[1], "drop") == 0) {
    agent_snapshot_drop(server, tokens[2]);
  } else {
    agent_error(server, "bad_request", "use snapshot save/list/drop", "");
  }
}

static void agent_cmd_diff(DebugServer* server, char const*, char** tokens,
                           u32 count) {
  if (count >= 3) {
    agent_diff(server, tokens[1], tokens[2]);
  } else {
    agent_error(server, "bad_request", "diff needs two snapshot names", "");
  }
}

static bool agent_hit_tracked(DebugServer const* server, u32 pc) {
  for (u32 i = 0; i < server->hit_slots; i++) {
    if (server->hit_pc[i] == pc) {
      return true;
    }
  }
  return false;
}

static void agent_cmd_disas(DebugServer* server, char const*, char** tokens,
                            u32 count) {
  u32 address = server->machine->cpu.pc;
  if (count >= 2 && !parse_u32_hex(tokens[1], &address)) {
    agent_error(server, "bad_hex", "invalid disassembly address", "");
    return;
  }
  u32 instructions = DEBUG_DISAS_DEFAULT_COUNT;
  if (count >= 3 && !parse_u32_auto(tokens[2], &instructions)) {
    agent_error(server, "bad_request", "invalid instruction count", "");
    return;
  }
  if (instructions > DEBUG_DISAS_MAX_COUNT) {
    agent_error(server, "too_many", "disassembly is limited to 64 instructions",
                "");
    return;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"disas\":[");
  for (u32 i = 0; i < instructions; i++) {
    u32 pc = address + i * 4u;
    u32 word = 0;
    char instruction[96] = {};
    if (!guest_disassemble(server, pc, instruction, (iz)sizeof(instruction),
                           &word)) {
      break;
    }
    text_appendf(&text,
                 "%s{\"pc\":\"0x%08X\",\"word\":\"0x%08X\",\"text\":\"%s\"}",
                 i ? "," : "", pc, word, instruction);
  }
  text_append(&text, "]}");
  agent_send_text(server, &text);
}

static void agent_trace_hits(DebugServer* server, char** tokens, u32 count) {
  if (count == 3 && strcmp(tokens[2], "clear") == 0) {
    for (u32 i = 0; i < server->hit_slots; i++) {
      server->hit_count[i] = 0;
    }
  } else if (count >= 3 && strcmp(tokens[2], "show") != 0) {
    server->hit_slots = 0;
    for (u32 i = 2; i < count && server->hit_slots < DEBUG_HIT_COUNT; i++) {
      u32 pc = 0;
      if (!parse_u32_hex(tokens[i], &pc)) {
        agent_error(server, "bad_hex", "invalid trace address", "");
        return;
      }
      if (agent_hit_tracked(server, pc)) {
        continue;
      }
      server->hit_pc[server->hit_slots] = pc;
      server->hit_count[server->hit_slots] = 0;
      server->hit_slots++;
    }
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"hits\":[");
  for (u32 i = 0; i < server->hit_slots; i++) {
    text_appendf(&text, "%s{\"pc\":\"0x%08X\",\"hits\":%u}", i ? "," : "",
                 server->hit_pc[i], server->hit_count[i]);
  }
  text_append(&text, "]}");
  agent_send_text(server, &text);
}

static u32 trace_ring_start(u32 head, u32 count) {
  return (head + DEBUG_TRACE_RING - count) % DEBUG_TRACE_RING;
}

static void agent_trace_last_pcs(DebugServer* server, char** tokens,
                                 u32 count) {
  u32 wanted = AGENT_TRACE_DEFAULT_PCS;
  if (count >= 3 && !parse_u32_auto(tokens[2], &wanted)) {
    agent_error(server, "bad_request", "invalid last-pcs count", "");
    return;
  }
  if (wanted > DEBUG_TRACE_RING) {
    wanted = DEBUG_TRACE_RING;
  }
  if (wanted > server->trace_pc_count) {
    wanted = server->trace_pc_count;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"last_pcs\":[");
  u32 start = trace_ring_start(server->trace_pc_head, wanted);
  for (u32 i = 0; i < wanted; i++) {
    u32 pc = server->trace_pc[(start + i) % DEBUG_TRACE_RING];
    text_appendf(&text, "%s\"0x%08X\"", i ? "," : "", pc);
  }
  text_appendf(&text, "],\"count\":%u,\"dropped\":%u}", wanted,
               server->trace_pc_count >= DEBUG_TRACE_RING ? 1u : 0u);
  agent_send_text(server, &text);
}

static void agent_trace_device(DebugServer* server, char** tokens, u32 count) {
  char const* filter = nullptr;
  u32 limit = DEBUG_TRACE_RING;
  for (u32 i = 2; i < count; i++) {
    char const* option = tokens[i];
    if (strcmp(option, "--region") != 0 && strcmp(option, "--limit") != 0) {
      continue;
    }
    if (i + 1 >= count) {
      agent_error(server, "bad_request", "missing value for trace option", "");
      return;
    }
    char const* value = tokens[++i];
    if (strcmp(option, "--region") == 0) {
      bool known = false;
      for (u32 r = 0; r < TRACE_REGION_COUNT; r++) {
        if (strcmp(value, TRACE_REGIONS[r]) == 0) {
          known = true;
          break;
        }
      }
      if (!known) {
        agent_error(server, "bad_request", "unknown trace region", "");
        return;
      }
      filter = value;
    } else {
      if (!parse_u32_auto(value, &limit) || limit == 0) {
        agent_error(server, "bad_request", "invalid trace limit", "");
        return;
      }
    }
  }
  if (limit > DEBUG_TRACE_RING) {
    limit = DEBUG_TRACE_RING;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"device_trace\":[");
  u32 emitted = 0;
  u32 total = server->trace_access_count;
  u32 start = trace_ring_start(server->trace_access_head, total);
  for (u32 i = 0; i < total; i++) {
    DebugTraceAccess const& access =
        server->trace_access[(start + i) % DEBUG_TRACE_RING];
    u32 region_index = access.region < TRACE_REGION_COUNT
                           ? access.region
                           : TRACE_FALLBACK_REGION;
    char const* region = TRACE_REGIONS[region_index];
    if (filter && strcmp(filter, region) != 0) {
      continue;
    }
    if (emitted >= limit) {
      break;
    }
    text_appendf(&text,
                 "%s{\"pc\":\"0x%08X\",\"cycles\":%llu,"
                 "\"region\":\"%s\",\"offset\":%u,"
                 "\"write\":%s,\"value\":\"0x%08X\"}",
                 emitted ? "," : "", access.pc,
                 (unsigned long long)access.cycles, region, access.offset,
                 access.write ? "true" : "false", access.value);
    emitted++;
  }
  text_appendf(&text, "],\"count\":%u,\"dropped\":%llu}", emitted,
               (unsigned long long)(server->trace_access_total > total
                                        ? server->trace_access_total - total
                                        : 0));
  agent_send_text(server, &text);
}

static void agent_cmd_trace(DebugServer* server, char const*, char** tokens,
                            u32 count) {
  if (count >= 2 && strcmp(tokens[1], "hits") == 0) {
    agent_trace_hits(server, tokens, count);
    return;
  }
  if (count >= 2 && strcmp(tokens[1], "last-pcs") == 0) {
    agent_trace_last_pcs(server, tokens, count);
    return;
  }
  if (count >= 2 && strcmp(tokens[1], "device") == 0) {
    agent_trace_device(server, tokens, count);
    return;
  }
  agent_error(server, "bad_request",
              "use trace last-pcs N, trace hits, or trace device", "");
}

static void agent_cmd_screenshot(DebugServer* server, char const*,
                                 char** tokens, u32 count) {
  char const* path = nullptr;
  for (u32 i = 1; i < count; i++) {
    if (strcmp(tokens[i], "--file") == 0) {
      if (i + 1 >= count) {
        agent_error(server, "bad_request", "screenshot --file needs a path", "");
        return;
      }
      path = tokens[++i];
    } else {
      agent_error(server, "bad_request", "screenshot needs --file PATH", "");
      return;
    }
  }
  if (!path) {
    agent_error(server, "bad_request", "screenshot needs --file PATH", "");
    return;
  }
  GpuDisplayArea area = gpu_display_area(&server->machine->gpu);
  iz scratch_bytes =
      (iz)area.width * area.height * AGENT_SCREENSHOT_BYTES_PER_PIXEL;
  Arena* scratch = arena_create(scratch_bytes + ARENA_HEADER_OFFSET);
  DEFER({ arena_destroy(scratch); });
  u32* pixels = push_array(scratch, u32, (iz)area.width * area.height);
  for (u32 y = 0; y < area.height; y++) {
    gpu_display_row(&server->machine->gpu, area, y, pixels + y * area.width);
  }
  int written = stbi_write_png(
      path, (int)area.width, (int)area.height, AGENT_SCREENSHOT_BYTES_PER_PIXEL,
      pixels, (int)area.width * AGENT_SCREENSHOT_BYTES_PER_PIXEL);
  if (!written) {
    agent_error(server, "screenshot_failed", "could not write PNG", "");
    return;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"screenshot\":{\"path\":");
  text_append_json_string(&text, path);
  text_appendf(&text, ",\"width\":%u,\"height\":%u}}", area.width,
               area.height);
  agent_send_text(server, &text);
}

static void agent_vram_hash(DebugServer* server) {
  u64 hash = FNV1A_64_OFFSET_BASIS;
  u8 const* vram = (u8 const*)server->machine->gpu.vram;
  for (u32 offset = 0; offset < DEBUG_VRAM_BYTES; offset++) {
    hash ^= vram[offset];
    hash *= FNV1A_64_PRIME;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_appendf(&text,
               "{\"ok\":true,\"proto\":1,\"vram\":{\"hash\":\"0x%016llX\","
               "\"bytes\":%u}}",
               (unsigned long long)hash, DEBUG_VRAM_BYTES);
  agent_send_text(server, &text);
}

static void agent_vram_rect(DebugServer* server, char** tokens) {
  u32 x = 0;
  u32 y = 0;
  u32 w = 0;
  u32 h = 0;
  if (!parse_u32_auto(tokens[2], &x) || !parse_u32_auto(tokens[3], &y) ||
      !parse_u32_auto(tokens[4], &w) || !parse_u32_auto(tokens[5], &h)) {
    agent_error(server, "bad_request", "invalid rectangle coordinates", "");
    return;
  }
  if (w == 0 || h == 0 ||
      (u64)w * (u64)h > (u64)AGENT_VRAM_RECT_MAX_PIXELS) {
    char message[96];
    std::snprintf(message, sizeof(message), "rectangle is limited to %u pixels",
                  AGENT_VRAM_RECT_MAX_PIXELS);
    agent_error(server, "rect_too_large", message, "");
    return;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_appendf(&text,
               "{\"ok\":true,\"proto\":1,\"rect\":{\"x\":%u,\"y\":%u,"
               "\"w\":%u,\"h\":%u,\"pixels\":[",
               x, y, w, h);
  u8 const* vram = (u8 const*)server->machine->gpu.vram;
  for (u32 row = 0; row < h; row++) {
    for (u32 col = 0; col < w; col++) {
      u16 pixel = 0;
      u32 offset = (((y + row) & (GPU_VRAM_HEIGHT - 1u)) * GPU_VRAM_WIDTH +
                    ((x + col) & (GPU_VRAM_WIDTH - 1u))) *
                   DEBUG_VRAM_BYTES_PER_PIXEL;
      mem_copy(&pixel, vram + offset, 2);
      text_appendf(&text, "%s%u", (row || col) ? "," : "", pixel);
    }
  }
  text_append(&text, "]}}");
  agent_send_text(server, &text);
}

static void agent_vram_dump(DebugServer* server, char** tokens) {
  char const* path = tokens[2];
  FILE* file = std::fopen(path, "wb");
  if (!file) {
    agent_error(server, "file_error", "could not open VRAM dump", "");
    return;
  }
  bool ok = false;
  {
    DEFER({ std::fclose(file); });
    u8 const* vram = (u8 const*)server->machine->gpu.vram;
    ok = std::fwrite(vram, 1, DEBUG_VRAM_BYTES, file) == DEBUG_VRAM_BYTES;
  }
  if (!ok) {
    agent_error(server, "file_error", "could not write VRAM dump", "");
    return;
  }
  TextBuffer text = {server->text, (iz)sizeof(server->text), 0};
  text_append(&text, "{\"ok\":true,\"proto\":1,\"vram\":{\"path\":");
  text_append_json_string(&text, path);
  text_appendf(&text, ",\"bytes\":%u}}", DEBUG_VRAM_BYTES);
  agent_send_text(server, &text);
}

static void agent_cmd_vram(DebugServer* server, char const*, char** tokens,
                           u32 count) {
  if (count >= 2 && strcmp(tokens[1], "hash") == 0) {
    agent_vram_hash(server);
    return;
  }
  if (count >= 6 && strcmp(tokens[1], "rect") == 0) {
    agent_vram_rect(server, tokens);
    return;
  }
  if (count >= 3 && strcmp(tokens[1], "dump") == 0) {
    agent_vram_dump(server, tokens);
    return;
  }
  agent_error(server, "bad_request",
              "use vram hash, vram rect, or vram dump PATH", "");
}

static void agent_cmd_subsystem(DebugServer* server, char const* command,
                                char**, u32) {
  char const* path = command;
  u32 depth = 1;
  if (strcmp(command, "spu") == 0) {
    agent_spu_summary(server);
    return;
  }
  if (strcmp(command, "cd") == 0) {
    path = "cdrom";
  }
  if (strcmp(command, "irq") == 0) {
    path = "interrupts";
  }
  if (strcmp(command, "timers") == 0 || strcmp(command, "dma") == 0) {
    depth = 2;
  }
  if (strcmp(command, "pad") == 0 || strcmp(command, "memcard") == 0) {
    path = "sio0.port";
    depth = 3;
  }
  agent_fields(server, path, depth, DebugFieldCategory::Count,
               DEBUG_FIELD_DEFAULT_LIMIT);
}

static void agent_cmd_help(DebugServer* server, char const*, char**, u32) {
  agent_help(server);
}

static void agent_cmd_schema(DebugServer* server, char const*, char**, u32) {
  agent_schema(server);
}

static void agent_cmd_detach(DebugServer* server, char const*, char**, u32) {
  agent_ok(server);
  close_socket(&server->client);
  server->halted = server->wait;
}

inline constexpr AgentCommand AGENT_COMMANDS[] = {
    {"state", "state [--subsystem PATH]", "state --subsystem gpu",
     agent_cmd_state},
    {"regs", "regs [--full]", "regs --full", agent_cmd_regs},
    {"read", "read ADDR [LEN] [--file PATH]", "read 0x80010000 64",
     agent_cmd_read},
    {"write", "write ADDR HEXBYTES", "write 0x80010000 00000000",
     agent_cmd_write},
    {"fields", "fields PATH [--depth N] [--limit N] [--category C]",
     "fields spu.voice[3] --depth 2", agent_cmd_fields},
    {"step", "step [COUNT]", "step 1", agent_cmd_step},
    {"run", "run [--max-cycles N] [--max-frames N] [--timeout-ms N]",
     "run --max-cycles 1000000 --timeout-ms 2000", agent_cmd_run},
    {"run-to",
     "run-to ADDR [--max-cycles N] [--max-frames N] [--timeout-ms N]",
     "run-to 0x80011C18 --max-cycles 1000000", agent_cmd_run},
    {"bp", "bp add ADDR | bp del ID | bp list", "bp add 0x80011C18",
     agent_cmd_bp},
    {"snapshot", "snapshot save NAME | snapshot list | snapshot drop NAME",
     "snapshot save before", agent_cmd_snapshot},
    {"diff", "diff BEFORE AFTER", "diff before after", agent_cmd_diff},
    {"gpu", "gpu", "gpu", agent_cmd_subsystem},
    {"timers", "timers", "timers", agent_cmd_subsystem},
    {"dma", "dma", "dma", agent_cmd_subsystem},
    {"irq", "irq", "irq", agent_cmd_subsystem},
    {"spu", "spu", "spu", agent_cmd_subsystem},
    {"cd", "cd", "cd", agent_cmd_subsystem},
    {"cdrom", "cdrom", "cdrom", agent_cmd_subsystem},
    {"mdec", "mdec", "mdec", agent_cmd_subsystem},
    {"sio0", "sio0", "sio0", agent_cmd_subsystem},
    {"pad", "pad", "pad", agent_cmd_subsystem},
    {"memcard", "memcard", "memcard", agent_cmd_subsystem},
    {"disc", "disc", "disc", agent_cmd_subsystem},
    {"bus", "bus", "bus", agent_cmd_subsystem},
    {"cache", "cache", "cache", agent_cmd_subsystem},
    {"cpu", "cpu", "cpu", agent_cmd_subsystem},
    {"gte", "gte", "gte", agent_cmd_subsystem},
    {"machine", "machine", "machine", agent_cmd_subsystem},
    {"disas", "disas [ADDR] [COUNT]", "disas 0x80011BF8 8", agent_cmd_disas},
    {"vram", "vram hash | vram rect X Y W H | vram dump PATH",
     "vram rect 0 0 16 16", agent_cmd_vram},
    {"screenshot", "screenshot --file PATH", "screenshot --file shot.png",
     agent_cmd_screenshot},
    {"trace",
     "trace last-pcs N | trace hits [ADDR...] | trace device [--region NAME] "
     "[--limit N]",
     "trace device --region gpu", agent_cmd_trace},
    {"help", "help", "help", agent_cmd_help},
    {"schema", "schema", "schema", agent_cmd_schema},
    {"detach", "detach", "detach", agent_cmd_detach},
};

u32 agent_command_count() { return (u32)countof(AGENT_COMMANDS); }

AgentCommand const* agent_command_table() { return AGENT_COMMANDS; }

static void agent_handle_line(DebugServer* server, char* line) {
  char* tokens[DEBUG_AGENT_MAX_TOKENS] = {};
  u32 count = agent_tokenize(line, tokens, DEBUG_AGENT_MAX_TOKENS);
  if (count == 0) {
    agent_error(server, "bad_request", "empty command", "");
    return;
  }
  char const* command = tokens[0];
  server->agent_command = command;
  for (u32 i = 0; i < countof(AGENT_COMMANDS); i++) {
    if (strcmp(command, AGENT_COMMANDS[i].name) == 0) {
      AGENT_COMMANDS[i].handler(server, command, tokens, count);
      return;
    }
  }
  agent_error(server, "unknown_command", "unknown command", "use help");
}

// No client yet: keep checking breakpoints while the machine runs so
// --break-at-entry can stop before a client attaches.
static bool debug_server_accept_client(DebugServer* server) {
  if (server->client != OS_SOCKET_INVALID) {
    return true;
  }
  OsSocket client = os_socket_accept(
      server->listener, server->halted ? DEBUG_POLL_TIMEOUT_MS : 0);
  if (client != OS_SOCKET_INVALID) {
    reset_client_state(server);
    server->client = client;
    server->had_client = true;
    server->halted = true;
  } else if (server->halted) {
    return false;
  }
  return true;
}

static void debug_server_reject_pending_clients(DebugServer* server) {
  while (os_socket_wait_readable(server->listener, 0)) {
    OsSocket extra = os_socket_accept(server->listener, 0);
    if (extra == OS_SOCKET_INVALID) {
      break;
    }
    os_socket_close(extra);
  }
}

static bool debug_server_ram_entry_reached(DebugServer* server) {
  if (!server->ram_entry_armed) {
    return false;
  }
  u32 pc = server->machine->cpu.pc;
  if (pc < DEBUG_RAM_ENTRY_BASE || pc >= DEBUG_RAM_ENTRY_END) {
    return false;
  }
  server->ram_entry_armed = false;
  return true;
}

static bool agent_should_step(DebugServer* server) {
  if (server->listener == OS_SOCKET_INVALID) {
    return false;
  }
  if (!debug_server_accept_client(server)) {
    return false;
  }
  if (server->halted) {
    debug_server_reject_pending_clients(server);
    char line[DEBUG_AGENT_LINE_MAX];
    AgentLineStatus status =
        agent_read_line(server, DEBUG_POLL_TIMEOUT_MS, line, (iz)sizeof(line));
    if (status == AgentLineStatus::TooLong) {
      agent_error(server, "bad_request", "request line is too long", "");
    } else if (status == AgentLineStatus::Ok) {
      if (strcmp(line, AGENT_INTERRUPT_COMMAND) == 0) {
        agent_stop(server, "interrupt", 0);
      } else {
        agent_handle_line(server, line);
      }
    }
    return !server->halted;
  }

  if (debug_server_ram_entry_reached(server)) {
    agent_stop(server, "breakpoint", 0);
    return false;
  }
  if (server->agent_run_to_valid &&
      server->machine->cpu.pc == server->agent_run_to_pc) {
    agent_stop(server, "breakpoint", 0);
    return false;
  }
  Breakpoint* bp = breakpoint_find_entry(server, server->machine->cpu.pc);
  if (bp &&
      (!server->skip_valid || server->skip_pc != server->machine->cpu.pc)) {
    bp->hits++;
    server->skip_valid = true;
    server->skip_pc = server->machine->cpu.pc;
    agent_stop(server, "breakpoint", bp->id);
    return false;
  }
  if (server->skip_valid && server->skip_pc == server->machine->cpu.pc) {
    server->skip_valid = false;
  }
  if (os_socket_wait_readable(server->client, 0)) {
    char line[DEBUG_AGENT_LINE_MAX];
    AgentLineStatus status =
        agent_read_line(server, 0, line, (iz)sizeof(line));
    if (status == AgentLineStatus::TooLong) {
      agent_error(server, "bad_request", "request line is too long", "");
    } else if (status == AgentLineStatus::Ok) {
      if (strcmp(line, AGENT_INTERRUPT_COMMAND) == 0) {
        agent_stop(server, "interrupt", 0);
        return false;
      }
      agent_error(server, "running", "the machine is running",
                  "send interrupt to halt before inspecting state");
    }
    if (server->halted || server->client == OS_SOCKET_INVALID) {
      return false;
    }
  }
  debug_server_reject_pending_clients(server);
  return true;
}

static void debug_trace_callback(void* ctx, char const* region, u32 offset,
                                 bool write, u32 value) {
  DebugServer* server = (DebugServer*)ctx;
  u8 region_id = (u8)TRACE_FALLBACK_REGION;
  for (u32 i = 0; i < TRACE_REGION_COUNT; i++) {
    if (strcmp(region, TRACE_REGIONS[i]) == 0) {
      region_id = (u8)i;
      break;
    }
  }
  DebugTraceAccess& access = server->trace_access[server->trace_access_head];
  access = {server->machine->cpu.current_pc,   offset,    value,
            server->machine->cpu.cycles_total, region_id, write};
  server->trace_access_head =
      (server->trace_access_head + 1) % DEBUG_TRACE_RING;
  server->trace_access_total++;
  if (server->trace_access_count < DEBUG_TRACE_RING) {
    server->trace_access_count++;
  }
}

static void agent_record_pc(DebugServer* server, u32 pc) {
  server->trace_pc[server->trace_pc_head] = pc;
  server->trace_pc_head = (server->trace_pc_head + 1) % DEBUG_TRACE_RING;
  if (server->trace_pc_count < DEBUG_TRACE_RING) {
    server->trace_pc_count++;
  }
  for (u32 i = 0; i < server->hit_slots; i++) {
    if (server->hit_pc[i] == pc) {
      server->hit_count[i]++;
    }
  }
}

static void agent_after_step(DebugServer* server) {
  agent_record_pc(server, server->machine->cpu.current_pc);
  u64 total = server->machine->cpu.cycles_total;
  u32 cycles = (u32)(total - server->agent_last_cycles);
  server->agent_last_cycles = total;
  if (server->machine->gpu.frame_ready) {
    server->agent_frames_run++;
  }
  if (server->agent_step_remaining > 0) {
    server->agent_step_remaining--;
    if (server->agent_step_remaining == 0) {
      agent_stop(server, "step", 0);
      return;
    }
  }
  if (server->agent_cycles_remaining > 0) {
    if (server->agent_cycles_remaining <= cycles) {
      server->agent_cycles_remaining = 0;
      agent_stop(server, "cycle_limit", 0);
      return;
    }
    server->agent_cycles_remaining -= cycles;
  }
  if (server->agent_frames_remaining > 0 &&
      server->agent_frames_run >= server->agent_frames_remaining) {
    agent_stop(server, "frame_limit", 0);
    return;
  }
  if (server->agent_timeout_ns > 0 &&
      os_time_ns() - server->agent_start_ns >= server->agent_timeout_ns) {
    agent_stop(server, "timeout", 0);
    return;
  }
}

bool debug_server_should_step(DebugServer* server) {
  DCHECK(server);
  if (server->json) {
    return agent_should_step(server);
  }
  if (server->listener == OS_SOCKET_INVALID) {
    return false;
  }
  if (!debug_server_accept_client(server)) {
    return false;
  }

  if (server->halted) {
    debug_server_reject_pending_clients(server);
    char payload[RSP_PACKET_MAX] = {};
    iz len = 0;
    bool interrupt = false;
    if (receive_packet(server, payload, (iz)sizeof(payload), &len,
                       DEBUG_POLL_TIMEOUT_MS, &interrupt)) {
      if (interrupt) {
        send_stop(server, RSP_SIGNAL_INTERRUPT, false);
      } else if (len > 0) {
        handle_packet(server, payload, len);
      }
    }
    return !server->halted;
  }

  if (debug_server_ram_entry_reached(server)) {
    server->halted = true;
    send_stop(server, RSP_SIGNAL_TRAP, false);
    return false;
  }

  if (server->skip_valid && server->skip_pc == server->machine->cpu.pc) {
    server->skip_valid = false;
  } else if (breakpoint_find(server, server->machine->cpu.pc)) {
    server->halted = true;
    server->skip_valid = true;
    server->skip_pc = server->machine->cpu.pc;
    send_stop(server, RSP_SIGNAL_TRAP, true);
    return false;
  }

  if (os_socket_wait_readable(server->client, 0)) {
    char payload[RSP_PACKET_MAX] = {};
    iz len = 0;
    bool interrupt = false;
    if (receive_packet(server, payload, (iz)sizeof(payload), &len, 0,
                       &interrupt)) {
      if (interrupt) {
        server->halted = true;
        send_stop(server, RSP_SIGNAL_INTERRUPT, false);
        return false;
      }
      if (len > 0) {
        handle_packet(server, payload, len);
      }
    }
  }
  debug_server_reject_pending_clients(server);
  return !server->halted;
}

void debug_server_after_step(DebugServer* server) {
  DCHECK(server);
  debug_state_invalidate(server->state);
  if (server->json) {
    agent_after_step(server);
    return;
  }
  if (server->single_step && !server->halted) {
    server->single_step = false;
    server->halted = true;
    send_stop(server, RSP_SIGNAL_TRAP, false);
  }
}
