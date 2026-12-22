// Distances between the nodes of a graph, as the build needs them.
// Promise: for every metric, "closer" here leads to the rows with the best scores.
// Design: docs/DESIGN.md section 9, docs/reviews/plan-b-search.md S3 and S4.
//
// All metrics build with the plain distance between the coded rows. That is right for kL2, and for
// kCosine it gives the same order as the cosine.
// For kDot a graph of plain distances would be wrong. So each row gets one more number,
// sqrt(R^2 - |x|^2), with R the longest length. All rows then have the length R, and the row closest
// to a query (which has 0 there) is the row with the highest product. That number would take the
// whole scale of the code, so it stays outside.
#pragma once

#include <cstdint>
#include <vector>

#include "index/graph_data.h"
#include "index/kernels.h"

namespace vw::index {

class GraphPoints {
  struct Point {
    uint32_t slot = 0;
    float scale = 0;
    float square = 0;  // squared length of the coded row
    float extra = 0;   // the added number for kDot
  };

 public:
  GraphPoints(const VectorSet& vectors, const CodeSet& codes, const GraphData& data);

  // The squared distance from one node to others.
  class From {
   public:
    From(const GraphPoints& all, uint32_t node) : all_(all), own_(all.points_[node]), code_(all.code(node)) {}
    float operator()(uint32_t other) const {
      const Point& to = all_.points_[other];
      const auto product = static_cast<float>(dot(code_, all_.code(other), all_.codes_.dim));
      const float extra = own_.extra - to.extra;
      return own_.square + to.square - 2 * own_.scale * to.scale * product + extra * extra;
    }
    void prefetch(uint32_t other) const {
      __builtin_prefetch(&all_.points_[other]);
      __builtin_prefetch(all_.code(other));
    }

   private:
    const GraphPoints& all_;
    const Point& own_;
    const int8_t* code_;
  };

  // The order in which the build inserts the nodes.
  std::vector<uint32_t> insert_order(uint64_t seed) const;

 private:
  const int8_t* code(uint32_t node) const {
    return codes_.codes.data() + static_cast<size_t>(points_[node].slot) * codes_.dim;
  }

  const CodeSet& codes_;
  std::vector<Point> points_;
};

// Repeatable random numbers for the build: the same input gives the same number.
inline uint64_t mix(uint64_t x) {  // splitmix64
  x += 0x9E3779B97F4A7C15U;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9U;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBU;
  return x ^ (x >> 31);
}

}  // namespace vw::index
