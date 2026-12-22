// Builds the links of a graph (HNSW: a graph with levels, each level with fewer nodes).
// Promise: every node gets inserted, or the result is false because `cancel` was set. With a
// pool of 0 workers the same input gives the same graph.
// Design: docs/DESIGN.md section 9, "Graph".
#pragma once

#include <atomic>

#include "index/graph_data.h"

namespace vw::index {

// `data` already holds the groups of equal rows.
bool build_links(const VectorSet& vectors, const CodeSet& codes, const GraphParams& params, ThreadPool& pool,
                 const std::atomic<bool>* cancel, GraphData& data);

}  // namespace vw::index
