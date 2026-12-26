#pragma once

#include "base.h"

#include <spdlog/details/log_msg.h>
#include <spdlog/sinks/base_sink.h>

#include <cstdio>
#include <mutex>
#include <string>

namespace slop {
namespace log {

// A file sink with an optional size cap. Records are written without colour and
// flushed immediately so a crash leaves the tail on disk. When appending would
// take the file past `max_bytes`, the file is emptied first and keeps the
// newest records; 0 means unlimited.
//
// Deriving from spdlog's sink base is spdlog's supported extension point; it is
// the one place in the core that uses inheritance and virtual dispatch.
class LogFileSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
  explicit LogFileSink(std::string path, u64 max_bytes = 0);
  ~LogFileSink() override;

  LogFileSink(LogFileSink const&) = delete;
  LogFileSink& operator=(LogFileSink const&) = delete;

  // Opens the file in append mode. Returns false and leaves the sink inert
  // when the path cannot be opened.
  [[nodiscard]] bool open();

protected:
  void sink_it_(spdlog::details::log_msg const& msg) override;
  void flush_() override;

private:
  [[nodiscard]] bool truncate();

  std::string path_;
  std::FILE* file_ = nullptr;
  u64 max_bytes_;
  u64 size_ = 0;
};

} // namespace log
} // namespace slop
