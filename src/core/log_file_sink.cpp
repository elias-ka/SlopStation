#include "log_file_sink.h"

#include <utility>

namespace slop {
namespace log {

LogFileSink::LogFileSink(std::string path, u64 max_bytes)
    : path_(std::move(path)), max_bytes_(max_bytes) {}

LogFileSink::~LogFileSink() {
  if (file_) {
    std::fclose(file_);
  }
}

bool LogFileSink::open() {
  file_ = std::fopen(path_.c_str(), "a");
  if (!file_) {
    return false;
  }
  if (std::fseek(file_, 0, SEEK_END) == 0) {
    long end = std::ftell(file_);
    size_ = end > 0 ? (u64)end : 0;
  }
  return true;
}

bool LogFileSink::truncate() {
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
  file_ = std::fopen(path_.c_str(), "w");
  if (!file_) {
    return false;
  }
  size_ = 0;
  return true;
}

void LogFileSink::sink_it_(spdlog::details::log_msg const& msg) {
  if (!file_) {
    return;
  }
  spdlog::memory_buf_t formatted;
  formatter_->format(msg, formatted);
  formatted.push_back('\n');

  u64 incoming = (u64)formatted.size();
  if (max_bytes_ != 0 && size_ + incoming > max_bytes_ && size_ > 0) {
    if (!truncate()) {
      return;
    }
  }
  size_t written = std::fwrite(formatted.data(), 1, formatted.size(), file_);
  size_ += (u64)written;
  // Flush every record so a crash still leaves the tail on disk.
  std::fflush(file_);
}

void LogFileSink::flush_() {
  if (file_) {
    std::fflush(file_);
  }
}

} // namespace log
} // namespace slop
