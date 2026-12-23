// The part of the simulated disk that tests call: faults, crashes, and looking at the disk.
#include <algorithm>

#include "base/plant.h"
#include "fs/sim_fs.h"

namespace vw {
namespace {

void add_number(std::set<uint64_t>& numbers, uint64_t number) {
  if (number == 0 || VW_PLANT("fs.sim_fault_forgets_the_earlier")) numbers.clear();
  if (number != 0) numbers.insert(number);
}

}  // namespace

void SimFs::stop() {
  std::lock_guard guard(mutex_);
  stopped_ = true;
}
void SimFs::crash_at(uint64_t number) {
  std::lock_guard guard(mutex_);
  add_number(crash_at_, number);
}
void SimFs::fail_sync_at(uint64_t number) {
  std::lock_guard guard(mutex_);
  add_number(fail_at_, number);
}
void SimFs::fail_write_at(uint64_t number) {
  std::lock_guard guard(mutex_);
  add_number(fail_at_, number);
}
void SimFs::fail_read_at(uint64_t number) {
  std::lock_guard guard(mutex_);
  add_number(fail_read_at_, number);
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

void SimFs::end_life(const std::string& what) {
  ++life_;
  stopped_ = false;
  crash_at_.clear();
  fail_at_.clear();
  fail_read_at_.clear();
  locks_.clear();
  trace_.push_back("-- " + what);
}

void SimFs::process_kill() {
  std::lock_guard guard(mutex_);
  end_life("process killed");
  // Nobody has a file open now. The system can forget lost content and also the length.
  for (const auto& [name, node] : names_now_) {
    if (node->old_after > 0 && coin()) drop_cache(*node, false);
  }
}

void SimFs::power_cut() {
  std::lock_guard guard(mutex_);
  end_life("power cut");
  Names names = names_durable_;
  const uint64_t fate = pick(4);  // 0 = every change arrived, 1 = none, 2 and 3 = by change
  bool one_is_missing = false;
  for (const NameChange& change : changes_) {
    if (fate == 1 || (fate >= 2 && coin())) {
      one_is_missing = true;
      continue;
    }
    if (one_is_missing && VW_PLANT("fs.sim_names_arrive_in_order")) continue;
    if (one_is_missing) VW_PROBE("fs.sim_later_name_without_an_earlier");
    apply(names, change);
  }
  // A folder sorts before everything below it, so one pass removes whole trees.
  std::erase_if(names, [&](const auto& item) {
    if (is_folder(names, parent_folder(item.first)) || VW_PLANT("fs.sim_lost_folder_keeps_files")) return false;
    VW_PROBE("fs.sim_lost_folder_took_a_name_along");
    return true;
  });
  if (VW_PLANT("fs.sim_rename_is_one_step")) {
    std::set<NodePtr> seen;
    std::erase_if(names, [&](const auto& item) { return !seen.insert(item.second).second; });
  }
  std::map<const Node*, NodePtr> survivors;  // a file with two names is cut once and stays one file
  for (auto& [name, node] : names) {
    NodePtr& after = survivors[node.get()];
    if (after != nullptr) VW_PROBE("fs.sim_two_names_of_one_file");
    if (after == nullptr) {
      after = std::make_shared<Node>();
      after->folder = node->folder;
      after->durable = survive(*node);
      after->cache = after->durable;
      after->blocks = node->blocks;
      after->blocks.resize((after->durable.size() + kBlockSize - 1) / kBlockSize);
    }
    node = after;
  }
  names_now_ = names;
  names_durable_ = std::move(names);
  changes_.clear();
  freed_.clear();  // the system counts its space again when it starts
}

uint64_t SimFs::operations() const {
  std::lock_guard guard(mutex_);
  return operations_;
}
uint64_t SimFs::reads() const {
  std::lock_guard guard(mutex_);
  return reads_;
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
  const auto it = names_now_.find(path);
  if (it == names_now_.end() || it->second->folder) return std::nullopt;
  return it->second->cache;
}

bool SimFs::flip_bit(const std::string& path, uint64_t bit) {
  std::lock_guard guard(mutex_);
  const auto it = names_now_.find(path);
  if (it == names_now_.end() || bit / 8 >= it->second->cache.size()) return false;
  const auto mask = static_cast<uint8_t>(1U << (bit % 8));
  it->second->cache[bit / 8] ^= mask;
  if (bit / 8 < it->second->durable.size()) it->second->durable[bit / 8] ^= mask;
  return true;
}

void SimFs::overwrite(const std::string& path, uint64_t offset, ByteSpan bytes) {
  std::lock_guard guard(mutex_);
  const auto it = names_now_.find(path);
  if (it == names_now_.end()) return;
  const Write write{offset, Bytes(bytes.begin(), bytes.end())};
  put(*it->second, it->second->cache, write);
  put(*it->second, it->second->durable, write);
}

void SimClock::advance(uint64_t ms) {
  wall_ += ms;
  steady_ += ms;
}
void SimClock::jump_wall(int64_t ms) {
  wall_ += static_cast<uint64_t>(ms);  // unsigned numbers wrap, so a negative jump goes back
  if (VW_PLANT("fs.sim_clocks_agree")) steady_ += static_cast<uint64_t>(ms);
}

void SimRandom::fill(std::span<uint8_t> out) {
  std::lock_guard guard(mutex_);
  for (uint8_t& byte : out) byte = static_cast<uint8_t>(random_());
}

}  // namespace vw
