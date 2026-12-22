// The content of the files on the simulated disk: space, writes, syncs, and what a power cut leaves.
#include "fs/sim_file.h"

#include <algorithm>

#include "base/plant.h"

namespace vw {
namespace {

constexpr uint64_t blocks_for(uint64_t bytes) { return bytes / kBlockSize + (bytes % kBlockSize != 0 ? 1 : 0); }

// Copies the part of a write that lies in `target`, which starts at `begin` in the file.
void copy_overlap(std::span<uint8_t> target, uint64_t begin, uint64_t offset, ByteSpan bytes) {
  const uint64_t from = std::max(begin, offset);
  const uint64_t to = std::min<uint64_t>(begin + target.size(), offset + bytes.size());
  if (from < to) std::ranges::copy(bytes.subspan(from - offset, to - from), target.subspan(from - begin).begin());
}

}  // namespace

bool SimFs::dead(const Handle& handle) const {
  return stopped_ || (handle.life != life_ && !VW_PLANT("fs.sim_old_files_work"));
}

uint64_t SimFs::free_bytes() const {
  std::set<const Node*> seen;  // a file with two names takes its space once
  uint64_t used = 0;
  for (const auto& [name, node] : names_now_) {
    if (seen.insert(node.get()).second) used += static_cast<uint64_t>(std::ranges::count(node->blocks, true));
  }
  for (const FreedSpace& freed : freed_) {
    if (freed.until > calls()) used += freed.blocks;
  }
  used *= kBlockSize;
  return used >= capacity_ ? 0 : capacity_ - used;
}

bool SimFs::is_full() const { return capacity_ != UINT64_MAX && free_bytes() < kBlockSize; }

// How many of these bytes find space. A block that the file already has costs nothing, a hole does.
uint64_t SimFs::room_for(const Node& node, uint64_t offset, uint64_t size) const {
  if (size == 0 || capacity_ == UINT64_MAX) return size;
  uint64_t free_blocks = free_bytes() / kBlockSize;
  for (uint64_t block = offset / kBlockSize; block <= (offset + size - 1) / kBlockSize; ++block) {
    if (block < node.blocks.size() && node.blocks[block]) continue;
    if (VW_PLANT("fs.sim_holes_are_free") && block * kBlockSize < node.cache.size()) continue;
    if (free_blocks == 0) return block * kBlockSize > offset ? block * kBlockSize - offset : 0;
    --free_blocks;
  }
  return size;
}

// Puts a write into `target`, the cache or the safe content of `node`, and takes the space.
void SimFs::put(Node& node, Bytes& target, const Write& write) {
  if (write.bytes.empty()) return;
  const uint64_t end = write.offset + write.bytes.size();
  if (target.size() < end) target.resize(end);
  copy_overlap(target, 0, write.offset, write.bytes);
  if (node.blocks.size() < blocks_for(end)) node.blocks.resize(blocks_for(end));
  for (uint64_t block = write.offset / kBlockSize; block < blocks_for(end); ++block) node.blocks[block] = true;
}

// The system drops the pages of this file, so reads show what is on the disk, with the waiting writes
// on top. It keeps the length of a file in memory as long as somebody has the file open.
void SimFs::drop_cache(Node& node, bool is_open) {
  const size_t size = node.cache.size();
  node.cache = node.durable;
  for (const Write& w : node.pending) put(node, node.cache, w);
  if (is_open && node.cache.size() < size) node.cache.resize(size);
  node.old_after = 0;
  VW_PROBE("fs.sim_old_content_later");
}

// One block of the drive after a power cut, in which `writes` were not synced.
void SimFs::damage_block(std::span<uint8_t> block, uint64_t begin, const std::vector<const Write*>& writes) {
  const auto garbage = [&](uint64_t from) {
    // A block that a removed file has used before can still hold its bytes, for example a complete
    // group of an old log. This is worse than noise, because it looks right.
    const bool stale = removed_ != nullptr && removed_->cache.size() >= begin + block.size() && coin();
    for (uint64_t i = from; i < block.size(); ++i) {
      block[i] = stale ? removed_->cache[begin + i] : static_cast<uint8_t>(random_());
    }
    if (stale) VW_PROBE("fs.sim_bytes_of_a_removed_file");
    if (tear_size_ == kBlockSize) VW_PROBE("fs.sim_garbage_in_a_4096_block");
    VW_PROBE("fs.sim_garbage");
  };
  if (pick(16) == 0) return garbage(0);
  const uint64_t arrived = pick(writes.size() + 1);
  for (uint64_t i = 0; i < arrived; ++i) copy_overlap(block, begin, writes[i]->offset, writes[i]->bytes);
  if (arrived == writes.size() || pick(4) != 0) return;
  // Torn: the front is one write newer. The rest is old, or the drive was in the middle of it.
  const uint64_t torn_at = 1 + pick(block.size() - 1);
  copy_overlap(block.first(torn_at), begin, writes[arrived]->offset, writes[arrived]->bytes);
  VW_PROBE("fs.sim_torn_block");
  if (coin()) garbage(torn_at);
}

// The content of a file after a power cut.
Bytes SimFs::survive(const Node& node) {
  if (node.pending.empty()) return node.durable;
  uint64_t end = node.durable.size();
  std::map<uint64_t, std::vector<const Write*>> by_block;
  for (const Write& w : node.pending) {
    const uint64_t write_end = w.offset + w.bytes.size();
    end = std::max(end, write_end);
    for (uint64_t b = w.offset / tear_size_; b * tear_size_ < write_end; ++b) by_block[b].push_back(&w);
  }
  Bytes result = node.durable;
  result.resize(end);
  // Half of the time the whole file shares one fate. Pure chance for each block would almost never
  // produce "everything arrived" or "nothing arrived" for a large write.
  const uint64_t fate = pick(4);  // 0 = all new, 1 = all old, 2 and 3 = by block
  for (const auto& [number, writes] : by_block) {
    const uint64_t begin = number * tear_size_;
    const std::span<uint8_t> block = std::span(result).subspan(begin, std::min(tear_size_, end - begin));
    if (fate >= 2) damage_block(block, begin, writes);
    if (fate == 0) {
      for (const Write* w : writes) copy_overlap(block, begin, w->offset, w->bytes);
    }
  }
  // The file length is separate information. It can be old while the content is new.
  if (end > node.durable.size() && fate != 0) {
    const uint64_t extra = end - node.durable.size();
    const uint64_t choice = pick(3);
    if (choice == 0) result.resize(node.durable.size());
    if (choice == 1) result.resize(node.durable.size() + pick(extra + 1));
  }
  return result;
}

Status SimFs::file_write(const Handle& file, uint64_t offset, ByteSpan bytes) {
  std::lock_guard guard(mutex_);
  if (dead(file)) return stopped_error();
  if (!file.writable && !VW_PLANT("fs.sim_read_only_file_is_writable")) return {Code::kIoError, file.path + " was opened to read"};
  const std::string what = "write " + file.path + " at " + std::to_string(offset) + ", " + std::to_string(bytes.size()) + " bytes";
  const Step step = begin(what);
  Node& node = *file.node;
  const uint64_t room = room_for(node, offset, bytes.size());
  bool full = room < bytes.size();
  if (!full && !bytes.empty() && is_full() && !VW_PLANT("fs.sim_full_disk_refuses_only_growth") && coin()) {
    full = true;  // a system that never writes over old data needs new space here too
    VW_PROBE("fs.sim_full_disk_refused_old_bytes");
  }
  // After an error or a crash, any first part may have arrived, also all of it. A full disk mostly
  // takes what still fits.
  uint64_t arrived = bytes.size();
  if (step != Step::kGo || full) arrived = pick(full ? 2 : 8) == 0 ? room : pick(room + 1);
  if (step == Step::kCrash && VW_PLANT("fs.sim_crash_leaves_no_part")) arrived = 0;
  if (arrived > 0) {
    const ByteSpan part = bytes.first(arrived);
    node.pending.push_back({offset, Bytes(part.begin(), part.end())});
    put(node, node.cache, node.pending.back());
  }
  if (step == Step::kCrash) return stopped_error();
  return error_of(full ? Step::kFull : step, what);
}

Status SimFs::file_sync(const Handle& file) {
  std::lock_guard guard(mutex_);
  if (dead(file)) return stopped_error();
  const Step step = begin("sync " + file.path);
  if (step == Step::kCrash) return stopped_error();
  Node& node = *file.node;
  if (step == Step::kGo) {
    // Only the waiting writes become safe. After a failed sync, cache and disk can differ for ever.
    for (const Write& w : node.pending) put(node, node.durable, w);
    node.pending.clear();
    return {};
  }
  node.durable = survive(node);
  node.pending.clear();
  // The system believes that the lost data is on the disk. It goes on showing the new content until
  // it drops the page from its cache: now, later or never.
  const uint64_t choice = VW_PLANT("fs.sim_never_shows_old_content") ? 2 : pick(3);
  if (choice == 0) {
    node.cache = node.durable;
    VW_PROBE("fs.sim_old_content_at_once");
  }
  if (choice == 1 && !VW_PLANT("fs.sim_old_content_only_at_once")) node.old_after = 2 + pick(6);
  return error_of(step, "sync " + file.path);
}

Result<size_t> SimFs::file_read(const Handle& file, uint64_t offset, std::span<uint8_t> out) {
  std::lock_guard guard(mutex_);
  if (dead(file)) return stopped_error();
  VW_TRY(begin_read("read " + file.path));
  if (unreadable_.contains(file.path)) return Status(Code::kIoError, "simulated read error in " + file.path);
  Node& node = *file.node;
  if (node.old_after > 0 && --node.old_after == 0) drop_cache(node, true);
  if (offset >= node.cache.size()) return size_t{0};
  const size_t n = std::min<size_t>(out.size(), node.cache.size() - offset);
  std::ranges::copy(std::span(node.cache).subspan(offset, n), out.begin());
  return n;
}

Result<uint64_t> SimFs::file_size(const Handle& file) {
  std::lock_guard guard(mutex_);
  if (dead(file)) return stopped_error();
  VW_TRY(begin_read("size of " + file.path));
  return static_cast<uint64_t>(file.node->cache.size());
}

}  // namespace vw
