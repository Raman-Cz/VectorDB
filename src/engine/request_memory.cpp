#include "engine/request_memory.h"

#include <utility>

#include "base/plant.h"

namespace vw {

void RequestMemory::go_over() {
  VW_PROBE("engine.request_over_budget");
  if (!VW_PLANT("engine.many_requests_over_budget")) turn_ = std::unique_lock(shared_.over_budget);
}

void RequestMemory::before_row(uint64_t text_bytes, uint64_t vector_bytes) {
  if (is_over() || VW_PLANT("engine_memory.words_cut_before_the_budget")) return;
  auto estimate = shared_.budget->reserve(kCutFactor * text_bytes + 3 * vector_bytes, shared_.kept_free());
  if (!estimate.ok()) return go_over();
  row_ = std::move(estimate).value();
}

void RequestMemory::after_row(uint64_t in_memtable, uint64_t until_answer) {
  if (is_over() || VW_PLANT("engine_memory.words_cut_before_the_budget")) return;
  const uint64_t exact = in_memtable + until_answer;
  if (exact > row_.bytes()) {
    auto more = shared_.budget->reserve(exact - row_.bytes(), shared_.kept_free());
    if (!more.ok()) return go_over();
    row_.merge(std::move(more).value());
  }
  in_memtable_.merge(shared_.budget->force(in_memtable));
  until_answer_.merge(shared_.budget->force(until_answer));
  row_.release();
}

Reservation RequestMemory::for_memtable() {
  if (!is_over()) return std::move(in_memtable_);
  // The committer asks for everything again. These parts would count two times.
  row_.release();
  in_memtable_.release();
  until_answer_.release();
  return {};
}

}  // namespace vw
