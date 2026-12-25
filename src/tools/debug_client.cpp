#include "agent_protocol.h"
#include "base.h"

#include <cstdio>
#include <print>
#include <string_view>

static constexpr iz RESPONSE_CAPACITY = 16384;
static constexpr iz JSON_DOCUMENT_CAPACITY = 8192;
static constexpr iz ADDRESS_HOST_CAPACITY = 64;
static constexpr u16 DEFAULT_PORT = 1234;
static constexpr char DEFAULT_HOST[] = "127.0.0.1";
static constexpr u32 DEFAULT_WAIT_MS = 5000;
static constexpr u32 RUN_WAIT_MS = 30000;
static constexpr u32 TIMEOUT_MARGIN_MS = 5000;

static void usage(char const* name) {
  std::println("Usage: {} --connect [ADDR:]PORT [--json] COMMAND [ARGS...]",
               name);
  std::println("       {} help --json", name);
  std::println("       {} schema", name);
  std::print("Commands:");
  iz line_len = 10;
  for (u32 i = 0; i < countof(AGENT_COMMAND_HELP); i++) {
    char const* command = AGENT_COMMAND_HELP[i].name;
    iz len = (iz)std::strlen(command);
    if (line_len + 2 + len > 78) {
      std::print("\n          ");
      line_len = 10;
    }
    std::print("{}{}", i ? ", " : " ", command);
    line_len += (i ? 2 : 1) + len;
  }
  std::println("");
  std::println(
      "Exit codes: 0 success, 1 server error, 2 usage or connection failure");
}

static bool parse_address(Str address, char* host, iz host_cap, u16* port) {
  mem_set(host, 0, host_cap);
  *port = DEFAULT_PORT;
  if (address.len == 0) {
    return false;
  }
  iz colon = -1;
  for (iz i = 0; i < address.len; i++) {
    if (address.data[i] == ':') {
      colon = i;
    }
  }
  Str host_part = colon >= 0 ? str_take_head(address, colon) : Str{};
  Str port_part = colon >= 0 ? str_cut_head(address, colon + 1) : address;
  if (host_part.len > 0) {
    iz copy = host_part.len < host_cap - 1 ? host_part.len : host_cap - 1;
    mem_copy(host, host_part.data, copy);
  } else {
    mem_copy(host, DEFAULT_HOST, (iz)(sizeof(DEFAULT_HOST) - 1));
  }
  u32 value = 0;
  for (iz i = 0; i < port_part.len; i++) {
    if (port_part.data[i] < '0' || port_part.data[i] > '9') {
      return false;
    }
    value = value * 10u + (u32)(port_part.data[i] - '0');
  }
  *port = (u16)value;
  return true;
}

static void print_embedded_json(iz (*fill)(char*, iz)) {
  char text[JSON_DOCUMENT_CAPACITY] = {};
  fill(text, (iz)sizeof(text));
  std::println("{}", text);
}

static bool append_line_text(char* line, iz* at, iz capacity, char const* text,
                             iz len) {
  if (*at + len > capacity) {
    return false;
  }
  mem_copy(line + *at, text, len);
  *at += len;
  return true;
}

static bool append_command_arg(char* line, iz* at, iz capacity,
                               char const* arg) {
  iz len = (iz)std::strlen(arg);
  for (iz i = 0; i < len; i++) {
    if (arg[i] == '\n' || arg[i] == '\r') {
      return false;
    }
  }
  bool quote = len == 0;
  for (iz i = 0; i < len; i++) {
    if (arg[i] == ' ' || arg[i] == '\t' || arg[i] == '"') {
      quote = true;
      break;
    }
  }
  if (!quote) {
    return append_line_text(line, at, capacity, arg, len);
  }
  if (!append_line_text(line, at, capacity, "\"", 1)) {
    return false;
  }
  for (iz i = 0; i < len; i++) {
    if (arg[i] == '"') {
      if (!append_line_text(line, at, capacity, "\"\"", 2)) {
        return false;
      }
    } else if (!append_line_text(line, at, capacity, arg + i, 1)) {
      return false;
    }
  }
  return append_line_text(line, at, capacity, "\"", 1);
}

static bool build_command_line(int argc, char** argv, int first_command,
                               char* line, iz capacity, iz* out_len) {
  iz at = 0;
  // Reserve one byte for the trailing newline.
  iz const max_text = capacity - 1;
  for (int i = first_command; i < argc; i++) {
    if (i > first_command) {
      if (!append_line_text(line, &at, max_text, " ", 1)) {
        return false;
      }
    }
    if (!append_command_arg(line, &at, max_text, argv[i])) {
      return false;
    }
  }
  line[at++] = '\n';
  *out_len = at;
  return true;
}

int main(int argc, char** argv) {
  char const* connect = nullptr;
  int first_command = argc;
  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      usage(argv[0]);
      return 0;
    }
    if (arg == "--json") {
      continue;
    }
    if (arg == "--connect") {
      if (i + 1 >= argc) {
        std::println(stderr, "--connect requires [ADDR:]PORT");
        return 2;
      }
      connect = argv[++i];
      continue;
    }
    if (arg.starts_with("--")) {
      std::println(stderr, "unknown option: {}", arg);
      return 2;
    }
    first_command = i;
    break;
  }
  if (first_command >= argc) {
    usage(argv[0]);
    return 2;
  }
  Str command = str_from_cstr(argv[first_command]);
  if (command == "help" && first_command + 1 < argc &&
      std::string_view(argv[first_command + 1]) == "--json") {
    print_embedded_json(agent_help_json);
    return 0;
  }
  if (command == "schema" && first_command + 1 == argc) {
    print_embedded_json(agent_schema_json);
    return 0;
  }
  if (!connect) {
    std::println(stderr, "--connect is required");
    return 2;
  }

  char host[ADDRESS_HOST_CAPACITY] = {};
  u16 port = 0;
  if (!parse_address(str_from_cstr(connect), host, ADDRESS_HOST_CAPACITY,
                     &port)) {
    std::println(stderr, "invalid --connect address");
    return 2;
  }
  OsSocket socket = os_socket_connect(host, port);
  if (socket == OS_SOCKET_INVALID) {
    std::println(stderr, "could not connect to {}:{}", host, port);
    return 2;
  }
  DEFER({ os_socket_close(socket); });

  char line[AGENT_REQUEST_LINE_MAX] = {};
  iz at = 0;
  if (!build_command_line(argc, argv, first_command, line,
                          (iz)sizeof(line), &at)) {
    std::println(stderr, "command line exceeds {} bytes",
                 AGENT_REQUEST_LINE_MAX - 1);
    return 2;
  }
  if (os_socket_send(socket, line, at) != at) {
    std::println(stderr, "could not send command");
    return 2;
  }

  char response[RESPONSE_CAPACITY] = {};
  iz response_len = 0;
  u32 wait_ms =
      command == "run" || command == "run-to" ? RUN_WAIT_MS : DEFAULT_WAIT_MS;
  for (int i = first_command; i + 1 < argc; i++) {
    if (std::string_view(argv[i]) == "--timeout-ms") {
      u32 value = (u32)std::strtoul(argv[i + 1], nullptr, 0);
      wait_ms = value + TIMEOUT_MARGIN_MS;
    }
  }
  while (response_len < RESPONSE_CAPACITY - 1) {
    if (!os_socket_wait_readable(socket, wait_ms)) {
      std::println(stderr, "timed out waiting for the debug server");
      return 2;
    }
    iz cap = RESPONSE_CAPACITY - 1 - response_len;
    iz n = os_socket_recv(socket, response + response_len, cap);
    if (n <= 0) {
      break;
    }
    iz end = response_len + n;
    iz newline = response_len;
    while (newline < end && response[newline] != '\n') {
      newline++;
    }
    if (newline < end) {
      response_len = newline;
      break;
    }
    response_len = end;
  }
  response[response_len] = 0;
  if (response_len == 0) {
    std::println(stderr, "debug server closed the connection");
    return 2;
  }
  std::println("{}", response);
  if (strstr(response, "\"ok\":false") != nullptr) {
    return 1;
  }
  return 0;
}
