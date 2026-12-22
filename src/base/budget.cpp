#include "base/budget.h"

#include <string>

namespace vw {

Reservation& Reservation::operator=(Reservation&& other) noexcept {
  if (this != &other) {
    release();
    budget_ = std::exchange(other.budget_, nullptr);
    bytes_ = std::exchange(other.bytes_, 0);
  }
  return *this;
}

void Reservation::release() {
  if (budget_ != nullptr) budget_->used_.fetch_sub(bytes_, std::memory_order_relaxed);
  budget_ = nullptr;
  bytes_ = 0;
}

void Reservation::merge(Reservation&& other) {
  if (budget_ == nullptr) {
    *this = std::move(other);
    return;
  }
  bytes_ += std::exchange(other.bytes_, 0);
  other.budget_ = nullptr;
}

Result<Reservation> MemoryBudget::reserve(uint64_t bytes, uint64_t keep_free) {
  uint64_t used = used_.load(std::memory_order_relaxed);
  do {
    const uint64_t free = used < limit_ ? limit_ - used : 0;
    if (free < keep_free || free - keep_free < bytes) {
      return Status(Code::kResourceExhausted, "memory budget is full: " + std::to_string(used) + " of " +
                                                  std::to_string(limit_) + " bytes are used, " +
                                                  std::to_string(bytes) + " more are needed");
    }
  } while (!used_.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
  return Reservation(this, bytes);
}

Reservation MemoryBudget::force(uint64_t bytes) {
  used_.fetch_add(bytes, std::memory_order_relaxed);
  return {this, bytes};
}

}  // namespace vw
