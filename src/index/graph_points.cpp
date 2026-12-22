#include "index/graph_points.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

#include "base/plant.h"

namespace vw::index {
namespace {

double length_of(const float* row, uint32_t dim) {
  double squares = 0;
  for (uint32_t i = 0; i < dim; ++i) squares += static_cast<double>(row[i]) * static_cast<double>(row[i]);
  return std::sqrt(squares);
}

}  // namespace

GraphPoints::GraphPoints(const VectorSet& vectors, const CodeSet& codes, const GraphData& data)
    : codes_(codes), points_(data.nodes) {
  for (uint32_t node = 0; node < data.nodes; ++node) {
    const uint32_t slot = data.first_row(node);
    points_[node] = {slot, codes.scales[slot], codes.lengths[slot] * codes.lengths[slot], 0};
  }
  if (vectors.metric != Metric::kDot) return;
  std::vector<double> lengths(data.nodes);
  double longest = 0;
  for (uint32_t node = 0; node < data.nodes; ++node) {
    lengths[node] = length_of(vectors.at(points_[node].slot), vectors.dim);
    longest = std::max(longest, lengths[node]);
  }
  for (uint32_t node = 0; node < data.nodes; ++node) {
    // R^2 - x^2 as a product, so that rows of nearly equal length keep their difference.
    points_[node].extra = static_cast<float>(std::sqrt((longest - lengths[node]) * (longest + lengths[node])));
  }
}

std::vector<uint32_t> GraphPoints::insert_order(uint64_t seed) const {
  std::vector<uint32_t> order(points_.size());
  std::iota(order.begin(), order.end(), 0U);
  if (codes_.metric == Metric::kDot && !VW_PLANT("index.longest_not_first")) {
    // The longest rows are the best answers for many queries, so the others must link to them.
    std::stable_sort(order.begin(), order.end(),
                     [this](uint32_t a, uint32_t b) { return points_[a].extra < points_[b].extra; });
    return order;
  }
  // Similar rows often follow each other in the input. Threads that insert at the same time do not
  // see each other's nodes, so the order is shuffled.
  for (size_t i = order.size(); i > 1; --i) std::swap(order[i - 1], order[mix(seed ^ i) % i]);
  return order;
}

}  // namespace vw::index
