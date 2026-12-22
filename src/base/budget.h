// One memory budget for the whole database.
// Promise: the sum of all live reservations never goes above the limit, except for reservations
// that were made with force(). A reservation gives its bytes back when it is destroyed.
// Design: docs/DESIGN.md section 8, "Memory budget".
#pragma once

#include <atomic>
#include <cstdint>
#include <utility>

#include "base/status.h"

namespace vw {

class MemoryBudget;

class Reservation {
 public:
  Reservation() = default;
  Reservation(Reservation&& other) noexcept
      : budget_(std::exchange(other.budget_, nullptr)), bytes_(std::exchange(other.bytes_, 0)) {}
  Reservation& operator=(Reservation&& other) noexcept;
  Reservation(const Reservation&) = delete;
  Reservation& operator=(const Reservation&) = delete;
  ~Reservation() { release(); }

  uint64_t bytes() const { return bytes_; }
  void release();
  // Takes over the bytes of another reservation of the same budget.
  void merge(Reservation&& other);

 private:
  friend class MemoryBudget;
  Reservation(MemoryBudget* budget, uint64_t bytes) : budget_(budget), bytes_(bytes) {}
  MemoryBudget* budget_ = nullptr;
  uint64_t bytes_ = 0;
};

class MemoryBudget {
 public:
  explicit MemoryBudget(uint64_t limit) : limit_(limit) {}

  // `keep_free` bytes must stay unused after this reservation. Deletes pass 0; other writes pass
  // the space that merges and deletes need.
  Result<Reservation> reserve(uint64_t bytes, uint64_t keep_free = 0);
  // Never fails. Recovery uses it: data that is already stored must stay readable.
  Reservation force(uint64_t bytes);

  uint64_t used() const { return used_.load(std::memory_order_relaxed); }
  uint64_t limit() const { return limit_; }

 private:
  friend class Reservation;
  const uint64_t limit_;
  std::atomic<uint64_t> used_{0};
};

}  // namespace vw
