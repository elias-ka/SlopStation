#include "log.h"

#include "log_file_sink.h"

#include <spdlog/logger.h>
#include <spdlog/pattern_formatter.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace slop {
namespace log {
namespace {

// One logger per channel, indexed by Channel. The logger's name is the channel
// name, which the pattern prints as `%n`, and its level is that channel's
// level.
std::shared_ptr<spdlog::logger> g_loggers[std::to_underlying(Channel::Count)];

// Every sink is shared by all channel loggers, so a record written through any
// channel reaches the same destinations.
std::vector<std::shared_ptr<spdlog::sinks::sink>> g_sinks;

// The values mirror spdlog's enum exactly, which the static assert pins.
spdlog::level::level_enum to_spdlog(Level level) {
  static_assert(std::to_underlying(Level::Trace) ==
                std::to_underlying(spdlog::level::trace));
  static_assert(std::to_underlying(Level::Debug) ==
                std::to_underlying(spdlog::level::debug));
  static_assert(std::to_underlying(Level::Info) ==
                std::to_underlying(spdlog::level::info));
  static_assert(std::to_underlying(Level::Warning) ==
                std::to_underlying(spdlog::level::warn));
  static_assert(std::to_underlying(Level::Error) ==
                std::to_underlying(spdlog::level::err));
  static_assert(std::to_underlying(Level::Critical) ==
                std::to_underlying(spdlog::level::critical));
  static_assert(std::to_underlying(Level::Off) ==
                std::to_underlying(spdlog::level::off));
  return static_cast<spdlog::level::level_enum>(std::to_underlying(level));
}

char const* const CHANNEL_NAMES[std::to_underlying(Channel::Count)] = {
    "core",   "cpu",        "bus",     "dma",  "gpu",  "spu",   "cdrom",
    "disc",   "mdec",       "gte",     "sio0", "sio1", "pad",   "card",
    "timers", "interrupts", "machine", "jit",  "host", "shell",
};
static_assert(countof(CHANNEL_NAMES) == (iz)std::to_underlying(Channel::Count),
              "CHANNEL_NAMES must match the Channel enum");

// `[channel] <level> file:line function: message`, with colour on the level.
char const* const PATTERN = "[%n] %^<%l>%$ %s:%# %!: %v";

bool logging_initialized() {
  return g_loggers[std::to_underlying(Channel::Core)] != nullptr;
}

spdlog::logger* channel_logger(Channel channel) {
  u32 index = std::to_underlying(channel);
  if (index >= std::to_underlying(Channel::Count)) {
    return nullptr;
  }
  return g_loggers[index].get();
}

} // namespace

void init(Level level) {
  if (logging_initialized()) {
    set_level(level);
    return;
  }

  g_sinks.clear();
  auto console = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
  g_sinks.push_back(console);

  for (u32 i = 0; i < std::to_underlying(Channel::Count); i++) {
    auto logger = std::make_shared<spdlog::logger>(
        CHANNEL_NAMES[i], g_sinks.begin(), g_sinks.end());
    logger->set_pattern(PATTERN);
    logger->set_level(to_spdlog(level));
    logger->flush_on(spdlog::level::warn);
    g_loggers[i] = std::move(logger);
  }
}

void shutdown() {
  for (auto& logger : g_loggers) {
    if (logger) {
      logger->flush();
      logger.reset();
    }
  }
  g_sinks.clear();
}

void set_level(Level level) {
  for (auto& logger : g_loggers) {
    if (logger) {
      logger->set_level(to_spdlog(level));
    }
  }
}

void set_level(Channel channel, Level level) {
  if (spdlog::logger* logger = channel_logger(channel)) {
    logger->set_level(to_spdlog(level));
  }
}

bool enabled(Channel channel, Level level) {
  if (level == Level::Off) {
    return false;
  }
  spdlog::logger* logger = channel_logger(channel);
  return logger != nullptr && logger->should_log(to_spdlog(level));
}

bool add_file_sink(Str path, u64 max_bytes) {
  if (!logging_initialized() || path.len == 0) {
    return false;
  }
  std::string text(path.data, (size_t)path.len);
  auto sink = std::make_shared<LogFileSink>(std::move(text), max_bytes);
  if (!sink->open()) {
    std::fprintf(stderr, "log: could not open %.*s\n", (int)path.len,
                 path.data);
    return false;
  }
  sink->set_formatter(std::make_unique<spdlog::pattern_formatter>(PATTERN));
  g_sinks.push_back(sink);
  for (auto& logger : g_loggers) {
    if (logger) {
      logger->sinks().push_back(sink);
    }
  }
  return true;
}

// Lambdas report themselves as `operator()`, sometimes with a space before the
// parentheses (`operator ()` on MSVC), which reads poorly in a log line.
char const* const LAMBDA_OPERATOR = "operator()";
constexpr size_t COMPACT_NAME_CAPACITY = 48;

bool starts_with_lambda_operator(char const* name) {
  return std::string_view(name).starts_with(LAMBDA_OPERATOR);
}

char const* function_name(char const* function) {
  if (!function) {
    return "-";
  }
  char compact[COMPACT_NAME_CAPACITY];
  bool has_space = false;
  for (size_t i = 0; i < COMPACT_NAME_CAPACITY - 1 && function[i] != '\0';
       i++) {
    if (function[i] == ' ') {
      has_space = true;
      break;
    }
  }
  if (!has_space) {
    return starts_with_lambda_operator(function) ? "lambda" : function;
  }
  size_t length = 0;
  for (char const* c = function; *c && length < COMPACT_NAME_CAPACITY - 1;
       c++) {
    if (*c != ' ') {
      compact[length++] = *c;
    }
  }
  compact[length] = '\0';
  return starts_with_lambda_operator(compact) ? "lambda" : function;
}

void write(Channel channel, Level level, SourceLoc loc, Str message) {
  spdlog::logger* logger = channel_logger(channel);
  if (!logger || !logger->should_log(to_spdlog(level))) {
    return;
  }
  spdlog::source_loc source{loc.file, (int)loc.line,
                            function_name(loc.function)};
  logger->log(source, to_spdlog(level), "{}",
              spdlog::string_view_t(message.data, (size_t)message.len));
}

} // namespace log
} // namespace slop
