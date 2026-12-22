// The final score of a row, and the list of the best k rows.
// Promise: scan and graph rank with the same two parts, so a row gets the same score and the
// same place among equal scores on every path.
// Design: docs/DESIGN.md section 9, "Joining".
#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "index/index.h"
#include "index/kernels.h"

namespace vw::index {

constexpr float kLowestScore = -std::numeric_limits<float>::infinity();

// Higher is better. A row with damaged numbers (NaN) gets the lowest score, so that the order of
// the hits always stays a valid order.
inline float full_score(const VectorSet& vectors, const float* query, uint32_t slot) {
  const float* row = vectors.at(slot);
  const float score = vectors.metric == Metric::kL2 ? 0.0F - std::sqrt(squared_distance(query, row, vectors.dim))
                                                    : dot(query, row, vectors.dim);
  return std::isnan(score) ? kLowestScore : score;
}

class TopK {
 public:
  // `options` must stay alive as long as this object.
  explicit TopK(const SearchOptions& options) : k_(options.k), better_{&options} {}

  void add(Hit hit) {
    if (heap_.size() < k_) {
      heap_.push_back(hit);
      std::push_heap(heap_.begin(), heap_.end(), better_);
    } else if (k_ > 0 && hit.score >= heap_.front().score && better_(hit, heap_.front())) {
      std::pop_heap(heap_.begin(), heap_.end(), better_);
      heap_.back() = hit;
      std::push_heap(heap_.begin(), heap_.end(), better_);
    }
  }
  // A row below this score cannot enter the list. A row with exactly this score still can.
  float entry_score() const { return heap_.size() < k_ ? kLowestScore : heap_.front().score; }
  std::vector<Hit> take() {
    std::sort_heap(heap_.begin(), heap_.end(), better_);
    return std::move(heap_);
  }

 private:
  struct Better {
    const SearchOptions* options;
    bool operator()(const Hit& a, const Hit& b) const {
      if (a.score != b.score) return a.score > b.score;
      return options->tie_before ? options->tie_before(a.slot, b.slot) : a.slot < b.slot;
    }
  };

  const size_t k_;
  const Better better_;
  std::vector<Hit> heap_;  // with "better" as the order of the heap, the worst hit is in front
};

}  // namespace vw::index
