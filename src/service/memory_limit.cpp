#include "service/memory_limit.h"

namespace vw::service {

bool MemoryLimit::take(uint64_t bytes) {
  // Adding first and checking later is shorter. But then a request that is refused would take
  // memory for a moment, and another one could be refused for no reason.
  uint64_t before = used_.load();
  do {
    if (bytes > limit_ - before) return false;
  } while (!used_.compare_exchange_weak(before, before + bytes));
  return true;
}

bool MemoryShare::grow_to(uint64_t bytes) {
  if (bytes <= bytes_) return true;
  if (limit_ == nullptr || !limit_->take(bytes - bytes_)) return false;
  bytes_ = bytes;
  return true;
}

void MemoryShare::clear() {
  if (limit_ != nullptr) limit_->give_back(std::exchange(bytes_, 0));
}

}  // namespace vw::service
