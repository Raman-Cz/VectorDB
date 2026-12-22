// The part of SimFs that tests call: switching faults on and looking at the disk.
#include "fs/sim_fs.h"

namespace vw {

void SimFs::crash_at(uint64_t number) {
  std::lock_guard guard(mutex_);
  crash_at_ = number;
}
void SimFs::fail_sync_at(uint64_t number) {
  std::lock_guard guard(mutex_);
  fail_sync_at_ = number;
}
void SimFs::fail_write_at(uint64_t number) {
  std::lock_guard guard(mutex_);
  fail_write_at_ = number;
}
void SimFs::set_capacity(uint64_t bytes) {
  std::lock_guard guard(mutex_);
  capacity_ = bytes;
}
void SimFs::set_unreadable(const std::string& path, bool unreadable) {
  std::lock_guard guard(mutex_);
  if (unreadable) {
    unreadable_.insert(path);
  } else {
    unreadable_.erase(path);
  }
}

uint64_t SimFs::operations() const {
  std::lock_guard guard(mutex_);
  return operations_;
}
bool SimFs::stopped() const {
  std::lock_guard guard(mutex_);
  return stopped_;
}
std::vector<std::string> SimFs::trace() const {
  std::lock_guard guard(mutex_);
  return trace_;
}

std::optional<Bytes> SimFs::content(const std::string& path) const {
  std::lock_guard guard(mutex_);
  auto it = names_now_.find(path);
  if (it == names_now_.end()) return std::nullopt;
  return it->second->cache;
}

bool SimFs::flip_bit(const std::string& path, uint64_t bit) {
  std::lock_guard guard(mutex_);
  auto it = names_now_.find(path);
  if (it == names_now_.end() || bit / 8 >= it->second->cache.size()) return false;
  const auto mask = static_cast<uint8_t>(1U << (bit % 8));
  it->second->cache[bit / 8] ^= mask;
  if (bit / 8 < it->second->durable.size()) it->second->durable[bit / 8] ^= mask;
  return true;
}

void SimFs::overwrite(const std::string& path, uint64_t offset, ByteSpan bytes) {
  std::lock_guard guard(mutex_);
  auto it = names_now_.find(path);
  if (it == names_now_.end()) return;
  const Write write{offset, Bytes(bytes.begin(), bytes.end())};
  apply(it->second->cache, write, write.bytes.size());
  apply(it->second->durable, write, write.bytes.size());
}

void SimRandom::fill(std::span<uint8_t> out) {
  std::lock_guard guard(mutex_);
  for (uint8_t& byte : out) byte = static_cast<uint8_t>(random_());
}

}  // namespace vw
