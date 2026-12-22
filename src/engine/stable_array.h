// Storage that grows and never moves: an array in blocks, and an arena for bytes.
// Promise: while one thread adds, other threads may read every item below a count that the adding
// thread published (release) after it wrote the item. They need no lock.
// Design: docs/DESIGN.md section 8, "Memtable".
//
// Blocks grow with the array: a new block has at most one eighth of the items before it, but not
// less than the smallest size. So a small array stays small, and a large one wastes at most 1/8.
#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "base/check.h"

namespace vw {

// Where an item lies. The sizes of all blocks are powers of two: the first 16 blocks have
// 2^smallest items, and then each group of 8 blocks has twice the size of the group before, up to
// 2^largest.
class BlockPlan {
 public:
  BlockPlan(uint32_t smallest, uint32_t largest) : smallest_(smallest), largest_(std::max(smallest, largest)) {}

  struct Place {
    uint32_t block;
    uint32_t offset;
    uint32_t size;  // items in this block
  };
  Place place(uint32_t item) const {
    const auto width = static_cast<uint32_t>(std::bit_width(item));
    const uint32_t shift = std::clamp(width < 4 ? 0U : width - 4, smallest_, largest_);
    return {8 * (shift - smallest_) + (item >> shift), item & ((1U << shift) - 1), 1U << shift};
  }

 private:
  uint32_t smallest_;
  uint32_t largest_;
};

// Each item is `width` values of T, one after the other.
template <class T>
class StableArray {
 public:
  StableArray(uint32_t width, uint32_t smallest, uint32_t largest)
      : width_(width), plan_(smallest, largest), directory_(nullptr) {
    grow_directory();
  }
  StableArray(const StableArray&) = delete;
  StableArray& operator=(const StableArray&) = delete;

  // --- Only the adding thread. ---
  // Returns the place of the next item. Nobody else may look at it before the count is published.
  T* add() {
    const BlockPlan::Place place = plan_.place(size_);
    if (place.offset == 0) add_block(place.size);
    ++size_;
    return blocks_[place.block].get() + static_cast<size_t>(place.offset) * width_;
  }
  uint32_t size() const { return size_; }
  uint64_t memory_bytes() const { return bytes_; }

  // --- Any thread, for items below a published count. ---
  T* at(uint32_t item) const {
    const BlockPlan::Place place = plan_.place(item);
    return directory_.load(std::memory_order_acquire)[place.block] + static_cast<size_t>(place.offset) * width_;
  }
  // Calls visit(first item, items, values) for each block with items below `count`.
  template <class Visit>
  void for_each_block(uint32_t count, const Visit& visit) const {
    for (uint32_t first = 0; first < count;) {
      const uint32_t items = std::min(plan_.place(first).size, count - first);
      if (!visit(first, items, at(first))) return;
      first += items;
    }
  }

 private:
  void add_block(uint32_t items) {
    VW_CHECK(size_ < UINT32_MAX);
    if (blocks_.size() == places_) grow_directory();
    // Numbers stay without a value here, because add() is followed by a write of the whole item.
    blocks_.push_back(std::make_unique_for_overwrite<T[]>(static_cast<size_t>(items) * width_));
    directories_.back()[blocks_.size() - 1] = blocks_.back().get();
    bytes_ += static_cast<uint64_t>(items) * width_ * sizeof(T) + kBlockOverhead;
  }
  // A reader may still use the old directory, so it stays until the end. All old ones together are
  // smaller than the new one.
  void grow_directory() {
    const size_t places = std::max<size_t>(places_ * 2, 4);
    auto larger = std::make_unique<T*[]>(places);
    for (size_t i = 0; i < blocks_.size(); ++i) larger[i] = blocks_[i].get();
    directory_.store(larger.get(), std::memory_order_release);
    directories_.push_back(std::move(larger));
    bytes_ += (places - places_) * sizeof(blocks_[0]) + places * sizeof(T*);
    blocks_.reserve(places);
    places_ = places;
  }

  static constexpr uint64_t kBlockOverhead = 8;  // what an allocator rounds up, on average

  const size_t width_;
  const BlockPlan plan_;
  std::atomic<T* const*> directory_;
  // The rest belongs to the adding thread.
  std::vector<std::unique_ptr<T*[]>> directories_;
  std::vector<std::unique_ptr<T[]>> blocks_;
  size_t places_ = 0;
  uint32_t size_ = 0;
  uint64_t bytes_ = 0;
};

// Bytes of any length that never move. The same rule for readers.
class StableBytes {
 public:
  StableBytes() { free_ = add_chunk(kSmallest); }

  std::span<uint8_t> add(size_t size) {
    if (size > free_.size()) {
      const uint64_t next = std::clamp(std::bit_floor(bytes_ / 8), kSmallest, kLargest);
      // A long item gets a chunk of its own. So less than 1/8 of a chunk is lost when a new one starts.
      if (size > next / 8) return add_chunk(size);
      free_ = add_chunk(next);
    }
    const std::span<uint8_t> out = free_.first(size);
    free_ = free_.subspan(size);
    return out;
  }
  uint64_t memory_bytes() const { return bytes_; }

 private:
  static constexpr uint64_t kSmallest = 1024;
  static constexpr uint64_t kLargest = 256 * 1024;

  std::span<uint8_t> add_chunk(uint64_t size) {
    chunks_.push_back(std::make_unique_for_overwrite<uint8_t[]>(size));
    bytes_ += size + 8 + 2 * sizeof(chunks_[0]);  // with the rounding of the allocator and of the vector
    return {chunks_.back().get(), size};
  }

  std::vector<std::unique_ptr<uint8_t[]>> chunks_;
  std::span<uint8_t> free_;  // what is left of the last common chunk
  uint64_t bytes_ = 0;
};

}  // namespace vw
