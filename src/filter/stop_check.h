// Asks the caller now and then whether the search must end.
// Promise: between two questions there is less than 10 ms of work. The skipped test "speed: the
// longest time between two stop questions" measures it.
// Design: docs/API.md section 5 (time_limit_ms).
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <vector>

#include "base/plant.h"

namespace vw::filter {

class StopCheck {
 public:
  explicit StopCheck(const std::function<bool()>& should_stop) : should_stop_(should_stop) {}

  // Call it before work of about `steps` nanoseconds; a rough number is enough. True means: stop
  // now, and do not use the result of the work that was cut. Once true, it stays true.
  bool spend(uint64_t steps) {
    if (steps < left_) {
      left_ -= steps;
      return false;
    }
    return ask();
  }
  // The same, but asks the caller in any case.
  bool ask() {
    if (!stopped_) stopped_ = should_stop_() && !VW_PLANT("filter.stop_ignored");
    left_ = stopped_ ? 0 : kStepsPerQuestion;
    return stopped_;
  }
  bool stopped() const { return stopped_; }

 private:
  static constexpr uint64_t kStepsPerQuestion = 1U << 16;
  const std::function<bool()>& should_stop_;
  uint64_t left_ = 0;  // so the first call asks
  bool stopped_ = false;
};

// Sorts by `order`, a function that gives a negative number, 0 or a positive number, and keeps one
// of each group of equal items. `total_bytes` is the size of all strings in the items. It merges
// step by step, because the items can be 64 MiB of similar strings, and only between two steps it
// can stop. After a stop the items are not sorted.
template <class Item, class Order>
void sort_distinct(std::vector<Item>& items, uint64_t total_bytes, const Order& order, StopCheck& stop) {
  const uint64_t steps_per_item = 32 + total_bytes / 16 / std::max<uint64_t>(items.size(), 1);
  const auto is_before = [&](const Item& a, const Item& b) { return order(a, b) < 0; };
  const auto at = [&](size_t i) { return items.begin() + static_cast<std::ptrdiff_t>(std::min(i, items.size())); };
  for (size_t width = 1; width < items.size(); width *= 2) {
    for (size_t i = 0; i + width < items.size(); i += 2 * width) {
      if (stop.spend(width * steps_per_item)) return;
      std::inplace_merge(at(i), at(i + width), at(i + 2 * width), is_before);
    }
  }
  if (stop.spend(items.size() * steps_per_item)) return;
  const auto is_same = [&](const Item& a, const Item& b) { return order(a, b) == 0; };
  items.erase(std::unique(items.begin(), items.end(), is_same), items.end());
}

}  // namespace vw::filter
