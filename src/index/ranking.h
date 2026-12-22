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

// Higher is better. Rounding can lift a cosine to 1.0000001, so it is cut to -1..1 here, in the one
// place that every path uses. A later cut would change the order of equal scores.
// A row with damaged numbers (NaN) gets the lowest score, so that the hits always have an order.
inline float full_score(const VectorSet& vectors, const float* query, uint32_t slot) {
  const float* row = vectors.at(slot);
  const float score = vectors.metric == Metric::kL2 ? 0.0F - std::sqrt(squared_distance(query, row, vectors.dim))
                                                    : dot(query, row, vectors.dim);
  if (std::isnan(score)) return kLowestScore;
  return vectors.metric == Metric::kCosine ? std::clamp(score, -1.0F, 1.0F) : score;
}

// Asks the caller now and then whether to stop. Every loop over rows reports its work here.
class StopQuestion {
 public:
  // `options` must stay alive as long as this object.
  explicit StopQuestion(const SearchOptions& options) : options_(options) {}
  // `rows` is the work since the last call. True: stop now.
  bool stop(uint64_t rows) {
    rows_ += rows;
    if (stopped_ || rows_ < kRowsPerQuestion || !options_.should_stop) return stopped_;
    rows_ = 0;
    stopped_ = options_.should_stop();
    return stopped_;
  }
  bool stopped() const { return stopped_; }

 private:
  static constexpr uint64_t kRowsPerQuestion = 1024;
  const SearchOptions& options_;
  uint64_t rows_ = 0;
  bool stopped_ = false;
};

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
