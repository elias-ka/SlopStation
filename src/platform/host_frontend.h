#pragma once

#include "base.h"

// The host side of a session. The headless CLI leaves most hooks null; the
// windowed application fills in pacing, audio, and frame presentation.
struct HostFrontend {
  void* ctx = nullptr;

  // Returns false when the host wants the session to stop.
  bool (*should_continue)(void* ctx) = nullptr;

  // True when the scheduled run should stop at a field boundary so the host
  // can present each field.
  bool stop_on_frame = false;

  // True when TTY output is flushed after every scheduled chunk instead of
  // once per field.
  bool flush_chunks = false;

  // Monotonic host time in nanoseconds, used to anchor a field deadline.
  u64 (*now_ns)(void* ctx) = nullptr;

  // Sleeps until the deadline. Null means no pacing.
  void (*pace)(void* ctx, u64 deadline_ns) = nullptr;

  // Frames the SPU should generate before the next field; 0 when no device
  // is open.
  u32 (*audio_wanted)(void* ctx) = nullptr;

  // Called after each finished field, before pacing.
  void (*after_field)(void* ctx) = nullptr;
};
