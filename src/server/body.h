// The body of one request while it arrives.
// Promise: all bodies together never hold more than kAllBodies bytes, and a slow client cannot hold a
// thread for longer than the time limit.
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
#include "service/memory_limit.h"

namespace vw::server {

using service::kMaxBody;

// To read one body into rows takes up to five times its size. So without this limit, 128 clients
// could use 40 GiB.
inline constexpr uint64_t kAllBodies = 4 * kMaxBody;

class BodyBuffer {
 public:
  BodyBuffer(std::shared_ptr<service::MemoryLimit> all_bodies, Clock& clock, uint32_t time_limit_ms, const std::atomic<bool>& stopping)
      : memory_(std::move(all_bodies)), clock_(clock), end_ms_(clock.steady_ms() + time_limit_ms), stopping_(stopping) {}

  // A string that grows step by step needs up to three times its size for a moment.
  void expect(uint64_t bytes) { text_.reserve(std::min<uint64_t>(bytes, kMaxBody)); }
  // False means that the server must not read on. refusal() then says why.
  bool add(std::string_view bytes);
  const std::string& text() const { return text_; }
  const Refusal& refusal() const { return refusal_; }

 private:
  service::MemoryShare memory_;
  Clock& clock_;
  const uint64_t end_ms_;
  const std::atomic<bool>& stopping_;
  std::string text_;
  Refusal refusal_{400, "invalid_argument", "the body ended early, or its next bytes did not come within 5 seconds"};
};

}  // namespace vw::server
