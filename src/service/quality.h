// The arithmetic of the quality report.
// Promise: the report never claims more than its samples show.
// Design: docs/DESIGN.md section 14.
#pragma once

#include <cstdint>
#include <vector>

#include "engine/types.h"

namespace vw::service {

// The share of the true best rows that a search found, from 0 to 1. A row counts as correct if its
// score reaches the score of the last true row: rows with equal scores are equally good.
// `truth` must have at least one hit.
double recall_of(const SearchResponse& found, const SearchResponse& truth);

struct Range {
  double low = 0;
  double high = 1;
};
// The Wilson range that holds the true mean in 95 of 100 cases. `samples` is the number of queries
// and not of rows: the k rows of one query are often all found or all lost together, so counting
// them alone would make the range too small.
Range wilson_95(double mean, uint64_t samples);

// The value that 5% of the queries are at or below. `recalls` must not be empty.
double lowest_5_percent(std::vector<double> recalls);

}  // namespace vw::service
