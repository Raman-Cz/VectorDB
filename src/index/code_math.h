// How a vector becomes 8-bit codes, for stored rows and for queries.
// Promise: `error` and `code_length` are never below the true values.
// Design: docs/DESIGN.md section 9, "Codes".
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "index/index.h"

namespace vw::index {

// A vector v is close to scale * codes. |v| means the length of v.
struct CodeFacts {
  float scale = 0;
  double error = 0;        // |v - scale * codes|, rounded up
  double code_length = 0;  // |scale * codes|, rounded up
  double length = 0;       // |v|, rounded up
};

CodeFacts encode(std::span<const double> v, int8_t* codes);

// The smallest float that is certainly not below `value`.
float round_up(double value);

// One query, ready to be compared with a CodeSet.
// For kL2 and kCosine the codes give the distance of q and x, so the mean is subtracted as for the
// rows. (For unit vectors, q.x = 1 - |q - x|^2 / 2.) This is more exact than the product when all
// rows have a large part in common, as text embeddings do: with a mean cosine of 0.8, 17 instead
// of 41 full comparisons.
// For kDot the lengths differ, so the codes give the product: q.x = q.mean + q.(x - mean).
struct QueryCodes {
  QueryCodes(const CodeSet& set, std::span<const float> query);
  std::vector<int8_t> codes;
  CodeFacts facts;
  double mean_product = 0;  // q.mean, for kDot
};

}  // namespace vw::index
