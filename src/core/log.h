#pragma once

#include "base.h"

#include <format>
#include <utility>

// One logging entry point for every target. The public header deliberately
// includes no spdlog header: only log.cpp and log_file_sink.* see the library.
//
//   LOG_INFO(Cdrom, "mounted disc: {}", path);
//
// The level check happens before formatting, so a filtered record costs one
// table lookup and formats nothing.

namespace slop {
namespace log {

enum class Level : u8 {
  Trace,
  Debug,
  Info,
  Warning,
  Error,
  Critical,
  Off,
};

// One channel per emulated subsystem. Append new subsystems before Count.
enum class Channel : u8 {
  Core,
  Cpu,
  Bus,
  Dma,
  Gpu,
  Spu,
  Cdrom,
  Disc,
  Mdec,
  Gte,
  Sio0,
  Sio1,
  Pad,
  Card,
  Timers,
  Interrupts,
  Machine,
  Jit,
  Host,
  Shell,
  Count,
};

struct SourceLoc {
  char const* file;
  u32 line;
  char const* function;
};

// Installs the coloured console sink and sets every channel to `level`.
void init(Level level = Level::Info);

// Flushes and releases the sinks. Logging after this is a no-op until init.
void shutdown();

// Sets the default for every channel.
void set_level(Level level);

// Overrides one channel; the rest keep their current level.
void set_level(Channel channel, Level level);

// Appends the same records to `path`, without colour. `max_bytes` of 0 means
// unlimited; at the cap the file is emptied and keeps the newest records.
[[nodiscard]] bool add_file_sink(Str path, u64 max_bytes = 0);

[[nodiscard]] bool enabled(Channel channel, Level level);

// Writes an already formatted message.
void write(Channel channel, Level level, SourceLoc loc, Str message);

template <typename... Args>
void write(Channel channel, Level level, SourceLoc loc,
           std::format_string<Args...> fmt, Args&&... args) {
  if (!enabled(channel, level)) {
    return;
  }
  constexpr iz MESSAGE_BUFFER_CAPACITY = 1024;
  char buffer[MESSAGE_BUFFER_CAPACITY];
  auto result = std::format_to_n(buffer, sizeof(buffer), fmt,
                                 std::forward<Args>(args)...);
  write(channel, level, loc, Str{buffer, (iz)(result.out - buffer)});
}

} // namespace log
} // namespace slop

// `channel` is the bare enumerator name: LOG_ERROR(Cpu, "...") writes to
// slop::log::Channel::Cpu.
#define LOG_GENERIC(level, channel, ...)                                       \
  ::slop::log::write(::slop::log::Channel::channel, ::slop::log::Level::level, \
                     ::slop::log::SourceLoc{__FILE__, __LINE__, __func__},     \
                     __VA_ARGS__)
#define LOG_TRACE(channel, ...) LOG_GENERIC(Trace, channel, __VA_ARGS__)
#define LOG_DEBUG(channel, ...) LOG_GENERIC(Debug, channel, __VA_ARGS__)
#define LOG_INFO(channel, ...) LOG_GENERIC(Info, channel, __VA_ARGS__)
#define LOG_WARNING(channel, ...) LOG_GENERIC(Warning, channel, __VA_ARGS__)
#define LOG_ERROR(channel, ...) LOG_GENERIC(Error, channel, __VA_ARGS__)
#define LOG_CRITICAL(channel, ...) LOG_GENERIC(Critical, channel, __VA_ARGS__)
