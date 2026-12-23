// The search for ids that are visible more than once in a collection.
// Promise: it finds every such id, and it names no other one. It keeps 8 bytes for each visible row,
// and the memory budget must grant them first.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "base/budget.h"
#include "engine/rows.h"

namespace vw {

// All rows of one collection that are visible at `seq`.
struct VisibleRows {
  std::string collection;  // its name, for the messages
  std::vector<const RowSource*> sources;
  uint64_t seq = 0;
};
using IdHash = std::function<uint64_t(std::string_view id)>;  // it should spread the ids well

// One line for each of the first 20 ids, and one with the number of the others. Empty: no id is
// visible twice. kResourceExhausted: `budget` has no room, and nothing was compared.
Result<std::vector<std::string>> find_double_ids(const VisibleRows& rows, const IdHash& hash, MemoryBudget& budget, uint64_t keep_free);

}  // namespace vw
