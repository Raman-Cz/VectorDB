// The memory of one put or set, from the first cut word to its answer.
// Promise: all callers together hold at most the memory budget plus one request. A request that does
// not fit is not refused here, because an estimate is too large for most texts. It waits for its
// turn, and only one request at a time may go over the budget. The committer then asks the budget
// for the exact size, and refuses it if there is no room.
// Design: docs/DESIGN.md section 8, "Memory budget".
#pragma once

#include <cstdint>
#include <mutex>

#include "engine/shared.h"

namespace vw {

// The highest heap while a text is cut, in bytes for each byte of the text, measured for texts of
// 2 KB to 4 MB: 23.6 times for words with spaces, 47.2 times for Chinese signs without spaces. The
// estimate counts for one row only, so it may be high.
inline constexpr uint64_t kCutFactor = 48;

class RequestMemory {
 public:
  explicit RequestMemory(Shared& shared) : shared_(shared) {}

  // Before the words of a row are cut. It can wait for the turn.
  void before_row(uint64_t text_bytes, uint64_t vector_bytes);
  // The row is ready, and the estimate ends. From now on it holds `in_memtable` bytes, which the
  // memtable takes over, and `until_answer` bytes.
  void after_row(uint64_t in_memtable, uint64_t until_answer);
  // The sum of all `in_memtable`, or nothing if the committer must ask the budget itself.
  Reservation for_memtable();

 private:
  bool is_over() const { return turn_.owns_lock(); }
  void go_over();

  Shared& shared_;
  std::unique_lock<std::mutex> turn_;  // of Shared::over_budget; held until the answer
  Reservation row_;                    // the estimate
  Reservation in_memtable_;
  Reservation until_answer_;
};

}  // namespace vw
