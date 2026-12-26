#pragma once

#include "base.h"

// Agent wire helpers: one request per line, simple quoted tokens, and the
// versioned JSON envelope. Shared by the server, the CLI, and tests.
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
inline constexpr u32 AGENT_VRAM_RECT_MAX_PIXELS = 2048;
inline constexpr u32 AGENT_TRACE_RING = 128;

// Single command table owned by debug_server.cpp: names, help text, and
// handlers stay aligned by construction rather than by positional tables.
struct DebugServer;
using AgentCommandHandler = void (*)(DebugServer*, char const* command,
                                     char** tokens, u32 count);
struct AgentCommand {
  char const* name;
  char const* usage;
  char const* example;
  AgentCommandHandler handler;
};

u32 agent_command_count();
AgentCommand const* agent_command_table();

// Shared discovery payloads. The server and the CLI print the same tables.
iz agent_help_json(char* out, iz cap);
iz agent_schema_json(char* out, iz cap);
