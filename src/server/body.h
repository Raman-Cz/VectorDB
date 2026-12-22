// The body of one request while it arrives.
// Promise: all bodies together never hold more than BodyMemory::kLimit bytes, and a slow client
// cannot hold a thread for longer than the time limit.
// Design: docs/API.md sections 8 and 9.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

#include "engine/database.h"
#include "server/access.h"
#include "service/json.h"

namespace vw::server {

using service::kMaxBody;

// Counts the bytes of all bodies that the server holds now. To read one body into rows takes up to
// five times its size, so without this limit 128 clients could use 40 GiB.
class BodyMemory {
 public:
  static constexpr uint64_t kLimit = 4 * kMaxBody;
  bool take(uint64_t bytes);
  void give_back(uint64_t bytes) { used_ -= bytes; }

 private:
  std::atomic<uint64_t> used_ = 0;
};

class BodyBuffer {
 public:
  BodyBuffer(BodyMemory& memory, Clock& clock, uint32_t time_limit_ms, const std::atomic<bool>& stopping)
      : memory_(memory), clock_(clock), end_ms_(clock.steady_ms() + time_limit_ms), stopping_(stopping) {}
  ~BodyBuffer() { memory_.give_back(text_.size()); }
  BodyBuffer(const BodyBuffer&) = delete;
  BodyBuffer& operator=(const BodyBuffer&) = delete;

  // A string that grows step by step needs up to three times its size for a moment.
  void expect(uint64_t bytes) { text_.reserve(std::min<uint64_t>(bytes, kMaxBody)); }
  // False means that the server must not read on. refusal() then says why.
  bool add(std::string_view bytes);
  const std::string& text() const { return text_; }
  const Refusal& refusal() const { return refusal_; }

 private:
  BodyMemory& memory_;
  Clock& clock_;
  const uint64_t end_ms_;
  const std::atomic<bool>& stopping_;
  std::string text_;
  Refusal refusal_{400, "invalid_argument", "the body ended early, or its next bytes did not come within 5 seconds"};
};

}  // namespace vw::server
