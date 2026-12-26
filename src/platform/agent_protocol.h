#pragma once

#include "base.h"

// Agent wire helpers: one request per line, simple quoted tokens, and the
// versioned JSON envelope. The server and its tests share these helpers.
inline constexpr iz AGENT_REQUEST_LINE_MAX = 1024;
inline constexpr char AGENT_DEFAULT_HOST[] = "127.0.0.1";
inline constexpr u16 AGENT_DEFAULT_PORT = 1234;
inline constexpr iz AGENT_ADDRESS_HOST_MAX = 64;

// Parses "[IPv4:]port"; an empty address selects the default host and port.
// Rejects extra colons, invalid IPv4 hosts, and missing/non-numeric/out-of-range
// ports or overlong hosts.
[[nodiscard]] bool agent_parse_address(Str address, char* host, iz host_cap,
                                       u16* port);
u32 agent_tokenize(char* line, char* tokens[], u32 capacity);
iz agent_ok_json(char* out, iz cap);
iz agent_error_json(char* out, iz cap, char const* code, char const* message,
                    char const* hint);
// Writes a JSON string body with quotes, escaping backslashes, quotes, and
// control bytes. Returns the number of bytes written, excluding the null.
iz agent_json_string(char* out, iz cap, char const* value);

// Shared protocol limits used by both the debug server and the schema table.
inline constexpr u32 AGENT_INLINE_READ_MAX = 4096;
inline constexpr u32 AGENT_FILE_READ_MAX = 1u << 20;
inline constexpr u32 AGENT_DISAS_MAX = 64;
// Both limits keep the largest response under DEBUG_RESPONSE_TEXT_MAX (16384).
inline constexpr u32 AGENT_VRAM_RECT_MAX_PIXELS = 2048;
inline constexpr u32 AGENT_TRACE_RING = 128;

// Command metadata shared by help, dispatch, and the CLI command list. The
// server's handler table is ordered to match this list.
struct AgentCommandHelp {
  char const* name;
  char const* usage;
  char const* example;
};

inline constexpr AgentCommandHelp AGENT_COMMAND_HELP[] = {
    {"state", "state [--subsystem PATH]", "state --subsystem gpu"},
    {"regs", "regs [--full]", "regs --full"},
    {"read", "read ADDR [LEN] [--file PATH]", "read 0x80010000 64"},
    {"write", "write ADDR HEXBYTES", "write 0x80010000 00000000"},
    {"fields", "fields PATH [--depth N] [--limit N] [--category C]",
     "fields spu.voice[3] --depth 2"},
    {"step", "step [COUNT]", "step 1"},
    {"run", "run [--max-cycles N] [--max-frames N] [--timeout-ms N]",
     "run --max-cycles 1000000 --timeout-ms 2000"},
    {"run-to",
     "run-to ADDR [--max-cycles N] [--max-frames N] [--timeout-ms N]",
     "run-to 0x80011C18 --max-cycles 1000000"},
    {"bp", "bp add ADDR | bp del ID | bp list", "bp add 0x80011C18"},
    {"snapshot", "snapshot save NAME | snapshot list | snapshot drop NAME",
     "snapshot save before"},
    {"diff", "diff BEFORE AFTER", "diff before after"},
    {"gpu", "gpu", "gpu"},
    {"timers", "timers", "timers"},
    {"dma", "dma", "dma"},
    {"irq", "irq", "irq"},
    {"spu", "spu", "spu"},
    {"cd", "cd", "cd"},
    {"cdrom", "cdrom", "cdrom"},
    {"mdec", "mdec", "mdec"},
    {"sio0", "sio0", "sio0"},
    {"pad", "pad", "pad"},
    {"memcard", "memcard", "memcard"},
    {"disc", "disc", "disc"},
    {"bus", "bus", "bus"},
    {"cache", "cache", "cache"},
    {"cpu", "cpu", "cpu"},
    {"gte", "gte", "gte"},
    {"machine", "machine", "machine"},
    {"disas", "disas [ADDR] [COUNT]", "disas 0x80011BF8 8"},
    {"vram", "vram hash | vram rect X Y W H | vram dump PATH",
     "vram rect 0 0 16 16"},
    {"screenshot", "screenshot --file PATH", "screenshot --file shot.png"},
    {"trace",
     "trace last-pcs N | trace hits [ADDR...] | trace device [--region NAME] "
     "[--limit N]",
     "trace device --region gpu"},
    {"help", "help", "help"},
    {"schema", "schema", "schema"},
    {"detach", "detach", "detach"},
};

// Shared discovery payloads. The server and the CLI print the same tables.
iz agent_help_json(char* out, iz cap);
iz agent_schema_json(char* out, iz cap);
