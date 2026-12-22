// A filter that is made ready once and then checked against many stored rows.
// Promise: gives the answer of matches(). The work for one row grows with its size and the number
// of rules, but only with the logarithm of the number of values of an `in`.
// Design: docs/DESIGN.md section 11, docs/CODE_RULES.md rule 8 (work is limited).
#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include "filter/filter.h"
#include "filter/stop_check.h"
#include "filter/stored_value.h"

namespace vw::filter {

// The values of an `in`, sorted and without repeated ones. `filter` must live longer.
std::vector<const Value*> distinct_values(const Filter& filter, StopCheck& stop);

class PreparedFilter {
 public:
  // `filter` must live longer than this object.
  PreparedFilter(const Filter& filter, StopCheck& stop);
  // After a stop the answer means nothing.
  bool matches(ByteSpan metadata, StopCheck& stop);

 private:
  struct Node {
    const Filter* filter = nullptr;
    size_t field = 0;                   // position in fields_
    std::vector<const Value*> values;   // for kIn: sorted, without repeated ones
    std::vector<Node> children;
  };
  void collect_fields(const Filter& filter);
  Node prepare(const Filter& filter, StopCheck& stop) const;
  void find_fields(ByteSpan metadata);
  bool holds(const Node& node, StopCheck& stop) const;
  bool rule_holds(const Node& rule, StopCheck& stop) const;

  std::vector<std::string_view> fields_;             // sorted, each once
  std::vector<std::optional<StoredValue>> found_;    // for each field its value in the current row
  Node root_;
};

}  // namespace vw::filter
