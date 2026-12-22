// Graph or scan, for one segment. All costs are in compared rows.
// Promise: the graph is chosen only if its estimate is below the cost of the scan, and its work
// limit is the cost of the scan. The worst case is then about two scans.
// Design: docs/DESIGN.md section 9, "Planner".
#pragma once

#include <algorithm>
#include <cstdint>

namespace vw {

struct GraphPlan {
  bool use_graph = false;
  uint64_t work_limit = 0;  // compared rows; above it the graph gives up
};
// `matches` of `rows` vectors pass the filter; it is above 0.
inline GraphPlan plan_graph(uint64_t rows, uint64_t matches, uint64_t effort) {
  const uint64_t scan = matches * 5 > rows ? rows : matches;
  const uint64_t graph = std::min(10 * effort * rows / matches, rows);
  return {graph < scan, scan};
}

}  // namespace vw
