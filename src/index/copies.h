// Finds rows with equal vectors, so that the graph holds each vector once.
// Promise: two rows share a node exactly if all their numbers are equal (0 and -0 are equal).
// Design: docs/DESIGN.md section 9, docs/reviews/plan-b-search.md S6.
#pragma once

#include "index/graph_data.h"

namespace vw::index {

// Sets data.nodes, data.row_at and data.rows. Node numbers follow the first row of each node.
void group_copies(const VectorSet& vectors, ThreadPool& pool, GraphData& data);

}  // namespace vw::index
