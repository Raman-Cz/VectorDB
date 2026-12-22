// Which nodes a walk on level 0 can meet, from a set of start nodes.
// The build uses it to choose the extra starts, and Graph::read uses it to check them.
// Promise: the work is one look at each link, however the links are arranged.
// Design: docs/DESIGN.md section 9, docs/DECISIONS.md D17.
#pragma once

#include <vector>

#include "index/graph_data.h"

namespace vw::index {

class Reach {
 public:
  explicit Reach(const GraphData& graph) : graph_(graph), met_(graph.nodes) {}

  // Adds everything that a walk from `node` can meet.
  void add(uint32_t node) {
    meet(node);
    while (!open_.empty()) {
      const uint32_t from = open_.back();
      open_.pop_back();
      for (const uint32_t next : graph_.neighbours(from, 0)) meet(next);
    }
  }
  bool has(uint32_t node) const { return met_.test(node); }
  bool complete() const { return met_.count() == graph_.nodes; }

 private:
  void meet(uint32_t node) {
    if (met_.test(node)) return;
    met_.set(node);
    open_.push_back(node);
  }

  const GraphData& graph_;
  Bitmap met_;
  std::vector<uint32_t> open_;  // met, but its links are not followed yet
};

}  // namespace vw::index
