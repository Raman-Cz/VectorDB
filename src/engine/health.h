// Whether the engine may still write.
// Promise: after the first stop_writing() nothing is written any more, and the first cause stays.
// Design: docs/DESIGN.md section 4, "Failure".
#pragma once

#include <atomic>
#include <exception>
#include <mutex>
#include <string>

#include "base/status.h"

namespace vw {

// Goes from "ready" to "read-only" once, and never back. After a failed write of the log or a
// failed sync, nobody may write, sync, publish or delete any more: a second sync can report
// success although the data is gone.
class Health {
 public:
  bool read_only() const { return read_only_.load(std::memory_order_acquire); }
  // It works without memory too, but the reason can lose its text then.
  void stop_writing(const Status& cause) noexcept {
    std::lock_guard guard(mutex_);
    if (!read_only_.load(std::memory_order_relaxed)) keep_reason(cause);
    read_only_.store(true, std::memory_order_release);
  }
  std::string reason() const {
    std::lock_guard guard(mutex_);
    return reason_;
  }
  // For a request that is surely not in the log.
  Status error() const noexcept {
    try {
      return {Code::kReadOnly, "the database only reads since an error. Reopen it. The error was: " + reason()};
    } catch (const std::exception&) {
      return {Code::kReadOnly, "out of memory"};
    }
  }

 private:
  void keep_reason(const Status& cause) noexcept {
    try {
      reason_ = cause.to_string();
    } catch (const std::exception&) {
      reason_ = "out of memory";  // short enough to need no memory
    }
  }

  std::atomic<bool> read_only_{false};
  mutable std::mutex mutex_;  // protects reason_
  std::string reason_;
};

}  // namespace vw
