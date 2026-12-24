#include "agent_protocol.h"
#include "base.h"

#include <cstdio>
#include <print>
#include <string_view>

static void usage(char const* name) {
  std::println("Usage: {} --connect [ADDR:]PORT [--json] COMMAND [ARGS...]",
               name);
  std::println("       {} help --json", name);
  std::println("       {} schema", name);
  std::println(
      "Commands: state, regs, read, write, fields, step, run, run-to, bp,");
  std::println(
      "          snapshot, diff, gpu, timers, dma, irq, spu, cdrom, mdec,");
  std::println(
      "          sio0, pad, memcard, disc, bus, cache, cpu, gte, machine,");
  std::println(
      "          disas, vram, screenshot, trace, help, schema, detach");
  std::println(
      "Exit codes: 0 success, 1 server error, 2 usage or connection failure");
}

static bool parse_address(Str address, char* host, iz host_cap, u16* port) {
  mem_set(host, 0, host_cap);
  *port = 1234;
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
    mem_copy(host, "127.0.0.1", 9);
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

static void print_local_help() {
  char text[8192] = {};
  agent_help_json(text, (iz)sizeof(text));
  std::println("{}", text);
}

static void print_local_schema() {
  char text[8192] = {};
  agent_schema_json(text, (iz)sizeof(text));
  std::println("{}", text);
}

int main(int argc, char** argv) {
  char const* connect = nullptr;
  bool json = false;
  int first_command = argc;
  for (int i = 1; i < argc; i++) {
    std::string_view arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      usage(argv[0]);
      return 0;
    }
    if (arg == "--json") {
      json = true;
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
  (void)json;
  if (first_command >= argc) {
    usage(argv[0]);
    return 2;
  }
  Str command = str_from_cstr(argv[first_command]);
  if (command == "help" && first_command + 1 < argc &&
      std::string_view(argv[first_command + 1]) == "--json") {
    print_local_help();
    return 0;
  }
  if (command == "schema" && first_command + 1 == argc) {
    print_local_schema();
    return 0;
  }
  if (!connect) {
    std::println(stderr, "--connect is required");
    return 2;
  }

  char host[64] = {};
  u16 port = 0;
  if (!parse_address(str_from_cstr(connect), host, (iz)sizeof(host), &port)) {
    std::println(stderr, "invalid --connect address");
    return 2;
  }
  OsSocket socket = os_socket_connect(host, port);
  if (socket == OS_SOCKET_INVALID) {
    std::println(stderr, "could not connect to {}:{}", host, port);
    return 2;
  }
  DEFER({ os_socket_close(socket); });

  char line[4096] = {};
  iz at = 0;
  for (int i = first_command; i < argc; i++) {
    iz len = (iz)std::strlen(argv[i]);
    if (i > first_command) {
      if (at + 1 >= (iz)sizeof(line)) {
        break;
      }
      line[at++] = ' ';
    }
    for (iz j = 0; j < len && at + 1 < (iz)sizeof(line); j++) {
      line[at++] = argv[i][j];
    }
  }
  line[at++] = '\n';
  if (os_socket_send(socket, line, at) != at) {
    std::println(stderr, "could not send command");
    return 2;
  }

  char response[16384] = {};
  iz response_len = 0;
  u32 wait_ms = command == "run" || command == "run-to" ? 30000 : 5000;
  for (int i = first_command; i + 1 < argc; i++) {
    if (std::string_view(argv[i]) == "--timeout-ms") {
      u32 value = (u32)std::strtoul(argv[i + 1], nullptr, 0);
      wait_ms = value + 5000;
    }
  }
  while (response_len < (iz)sizeof(response) - 1) {
    if (!os_socket_wait_readable(socket, wait_ms)) {
      std::println(stderr, "timed out waiting for the debug server");
      return 2;
    }
    iz cap = (iz)sizeof(response) - 1 - response_len;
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
