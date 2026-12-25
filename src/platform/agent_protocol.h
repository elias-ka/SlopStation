#pragma once

#include "base.h"

// Agent wire helpers: one request per line, simple quoted tokens, and the
// versioned JSON envelope. The server and its tests share these helpers.
inline constexpr iz AGENT_REQUEST_LINE_MAX = 1024;
u32 agent_tokenize(char* line, char* tokens[], u32 capacity);
iz agent_ok_json(char* out, iz cap);
iz agent_error_json(char* out, iz cap, char const* code, char const* message,
                    char const* hint);
// Writes a JSON string body with quotes, escaping backslashes, quotes, and
// control bytes. Returns the number of bytes written, excluding the null.
iz agent_json_string(char* out, iz cap, char const* value);
// Shared discovery payloads. The server and the CLI print the same tables.
iz agent_help_json(char* out, iz cap);
iz agent_schema_json(char* out, iz cap);
