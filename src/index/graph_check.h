// What the build does with a graph after the links are made: it repairs what searches would lose,
// and it measures how good the graph is.
// Promise: a graph that passed both steps and is trusted finds each row by its own vector.
// Design: docs/DESIGN.md section 9, docs/DECISIONS.md D17 and D18.
#pragma once

#include <atomic>

#include "index/graph_data.h"

namespace vw::index {

// The graph under test. `data` is the inside of `graph`.
struct Checked {
  const Graph& graph;
  GraphData& data;
  const VectorSet& vectors;
  const CodeSet& codes;
  ThreadPool& pool;
  const std::atomic<bool>* cancel;
};

// Fills data.starts and data.lost. Afterwards a complete walk meets every node. If `lost` is 0, a
// search with the vector of any node finds it. If this needs too many starts or rounds, it ends
// early, and the graph is not trusted.
// Both functions return false if `cancel` was set.
bool add_extra_starts(const Checked& checked);

// Sets data.recall: recall@10 at effort 100, with stored rows as queries.
bool measure_recall(const Checked& checked, const GraphParams& params);

}  // namespace vw::index
