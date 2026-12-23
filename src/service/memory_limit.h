// One limit for the memory that many requests use together.
// Promise: the shares of one limit never hold more bytes in sum than the limit allows. A share gives
// its bytes back when it ends, also after an error.
// Design: docs/API.md section 8.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

namespace vw::service {

class MemoryLimit {
 public:
  explicit MemoryLimit(uint64_t bytes) : limit_(bytes) {}
  MemoryLimit(const MemoryLimit&) = delete;
  MemoryLimit& operator=(const MemoryLimit&) = delete;
  uint64_t used() const { return used_; }

 private:
  friend class MemoryShare;
  bool take(uint64_t bytes);
  void give_back(uint64_t bytes) { used_ -= bytes; }

  const uint64_t limit_;
  std::atomic<uint64_t> used_ = 0;  // never above limit_
};

// The part of one request. It also keeps the limit alive: an answer can live longer than its database.
class MemoryShare {
 public:
  MemoryShare() = default;  // holds nothing and can never grow
  explicit MemoryShare(std::shared_ptr<MemoryLimit> limit) : limit_(std::move(limit)) {}
  ~MemoryShare() { clear(); }
  MemoryShare(MemoryShare&& other) noexcept : limit_(std::move(other.limit_)), bytes_(std::exchange(other.bytes_, 0)) {}
  MemoryShare& operator=(MemoryShare&&) = delete;

  uint64_t bytes() const { return bytes_; }
  // False means that the limit is reached. Then the share stays as it is.
  bool grow_to(uint64_t bytes);
  void clear();

 private:
  std::shared_ptr<MemoryLimit> limit_;
  uint64_t bytes_ = 0;
};

}  // namespace vw::service
