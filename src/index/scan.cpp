// The exact scan. The codes give each row a range that certainly holds its final score. Only rows
// whose range reaches the k-th best lower end are compared with full vectors.
//
// Why the range is certain. Take a row x = m + d, where m is the mean and d = s*c + r. The code
// holds s and c, and the stored error is at least |r|. The query as code is t*g, with the rest r'.
//
// 1. Error of the codes.
//    kDot:      q = t*g + r', so q.x = q.m + t*s*(g.c) + q.r + r'.(s*c). By Cauchy-Schwarz the true
//               product lies within |q||r| + |r'||s*c| of q.m + t*s*(g.c).
//    kL2:       p = q - m = t*g + r', so q - x = p - d = (t*g - s*c) + (r' - r). By the triangle
//               inequality the true distance lies within |r| + |r'| of |t*g - s*c|.
//    kCosine:   q.x = (|q|^2 + |x|^2 - |q - x|^2) / 2, with the distance as for kL2. |x|^2 is 1, wrong
//               by at most `unit_error`, which the build measured over all rows.
//    The integer product g.c is exact, and t*s is exact in 64-bit.
//
// 2. Error of the final score. The final score comes from a float kernel, not from exact numbers.
//    A product differs from the true one by at most G*|q||x|, with G = rounding_factor (kernels.h)
//    and |x| <= |m| + |s*c| + |r|. For kL2 the kernel gets the square with the relative error G. The
//    root halves that, and the rounding of the root itself is far below the other half.
//    Rows compete by this float score. So the range must hold the float score, not the true one.
//
// 3. Error of this file. All steps here are 64-bit: relative errors near 2^-53, against a spare
//    part of G of at least 6 * 2^-24. One place needs its own margin: |t*g - s*c|^2 is a difference
//    of large numbers, and `lengths` is a float. See kLengthSlack.
//
// 4. Tiny numbers. A float product below 2^-149 can vanish (underflow_error in kernels.h).
//
// A row is dropped only if the upper end of its range is below the k-th best lower end. Then k
// rows have a strictly higher float score, so no rule for equal scores can bring it back.
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <limits>
#include <vector>

#include "base/plant.h"
#include "index/check.h"
#include "index/code_math.h"
#include "index/index.h"
#include "index/ranking.h"

namespace vw::index {
namespace {

constexpr size_t kBlock = 64;                // rows compared between two looks at the bar
constexpr uint64_t kRowsPerQuestion = 4096;  // rows compared between two calls of should_stop
using Block = std::array<uint32_t, kBlock>;

// `lengths` is rounded up by less than 1.5 units of 2^-23, so its square is less than 4e-7 too
// large. The 64-bit rounding of the other terms is far below that.
constexpr double kLengthSlack = 4e-7;

// Walks over the allowed slots in blocks, from low to high.
class SlotBlocks {
 public:
  SlotBlocks(uint32_t count, const Bitmap* allowed) : count_(count), allowed_(allowed) {
    if (allowed_ != nullptr && !allowed_->words().empty()) bits_ = allowed_->words()[0];
  }
  size_t next(Block& out) {
    size_t n = 0;
    if (allowed_ == nullptr) {
      while (n < kBlock && at_ < count_) out[n++] = at_++;
      return n;
    }
    while (n < kBlock) {
      while (bits_ == 0) {
        if (++at_ >= allowed_->words().size()) return n;
        bits_ = allowed_->words()[at_];
      }
      out[n++] = at_ * 64 + static_cast<uint32_t>(std::countr_zero(bits_));
      bits_ &= bits_ - 1;
    }
    return n;
  }

 private:
  uint32_t count_;
  const Bitmap* allowed_;
  uint32_t at_ = 0;    // the next slot, or the current word of the bitmap
  uint64_t bits_ = 0;  // what is left of the current word
};

struct Range {
  double low;
  double high;
};

class RangeFinder {
 public:
  RangeFinder(const CodeSet& set, std::span<const float> query) : set_(set), query_(set, query) {
    double mean_square = 0;
    for (const float m : set.mean) mean_square += static_cast<double>(m) * static_cast<double>(m);
    mean_length_ = std::sqrt(mean_square);
    double query_square = 0;
    for (const float x : query) query_square += static_cast<double>(x) * static_cast<double>(x);
    if (!VW_PLANT("index.no_rounding_margin")) {
      rounding_ = rounding_factor(set.dim);
      tiny_ = underflow_error(set.dim);
      tiny_root_ = std::sqrt(tiny_);
    }
    if (VW_PLANT("index.no_error_term")) {
      query_.facts.error = 0;
      row_error_weight_ = 0;
    }
    const double unit_error = static_cast<double>(set.unit_error);
    const double longest_product = (1 + query_square) * (1 + unit_error);  // at least |q||x|
    cosine_squares_ = query_square + 1;
    cosine_slack_ = unit_error / 2 + rounding_ * longest_product + tiny_;
  }

  // What the codes say about one row.
  struct Row {
    double product;  // t*s*(g.c)
    double error;
    double length;
  };
  Row row(uint32_t slot) const {
    const int8_t* code = set_.codes.data() + static_cast<size_t>(slot) * set_.dim;
    return {static_cast<double>(query_.facts.scale) * static_cast<double>(set_.scales[slot]) *
                dot(query_.codes.data(), code, set_.dim),
            static_cast<double>(set_.errors[slot]) * row_error_weight_, static_cast<double>(set_.lengths[slot])};
  }

  Range range(const Row& row) const {
    if (set_.metric == Metric::kDot) {
      const double centre = query_.mean_product + row.product;
      const double slack = query_.facts.length * row.error + query_.facts.error * row.length +
                           rounding_ * query_.facts.length * (mean_length_ + row.length + row.error) + tiny_;
      return {centre - slack, centre + slack};
    }
    const Square square = square_of(row);
    const double error = row.error + query_.facts.error;
    const double nearest = std::max(std::sqrt(std::max(square.value - square.slack, 0.0)) - error, 0.0);
    const double farthest = std::sqrt(std::max(square.value, 0.0) + square.slack) + error;
    if (set_.metric == Metric::kL2) {
      // The root of the underflow error is the most that lost products can move a distance.
      return {-(farthest * (1 + rounding_) + tiny_root_), -(nearest * (1 - rounding_) - tiny_root_)};
    }
    return {(cosine_squares_ - farthest * farthest) / 2 - cosine_slack_,
            (cosine_squares_ - nearest * nearest) / 2 + cosine_slack_};
  }

  // Two square roots for each row would cost a third of the scan. So most rows are refused by their
  // squares. reach(bar) is the `nearest` at which the upper end of a range equals the bar, plus a
  // little: 1e-9 is far more than the rounding of these few steps.
  double reach(double bar) const {
    const double limit = set_.metric == Metric::kL2
                             ? (tiny_root_ - bar) / (1 - rounding_)
                             : std::sqrt(std::max(cosine_squares_ + 2 * (cosine_slack_ - bar), 0.0));
    return limit * (1 + 1e-9);
  }
  // True only if the upper end of the range is certainly below the bar of this reach.
  bool out_of_reach(const Row& row, double reach) const {
    if (set_.metric == Metric::kDot) return false;  // range() needs no root
    const Square square = square_of(row);
    const double limit = reach + row.error + query_.facts.error;
    return square.value - square.slack > limit * limit;
  }

 private:
  struct Square {
    double value;  // |t*g - s*c|^2
    double slack;
  };
  Square square_of(const Row& row) const {
    const double sum = query_.facts.code_length * query_.facts.code_length + row.length * row.length;
    return {sum - 2 * row.product, kLengthSlack * sum};
  }

  const CodeSet& set_;
  QueryCodes query_;
  double mean_length_ = 0;
  double rounding_ = 0;
  double tiny_ = 0;
  double tiny_root_ = 0;
  double row_error_weight_ = 1;
  double cosine_squares_ = 0;  // |q|^2 + 1
  double cosine_slack_ = 0;    // the unit error and the rounding of the kernel
};

struct Candidate {
  double high;
  uint32_t slot;
};

// The rows that can still be among the best k.
class Candidates {
 public:
  explicit Candidates(uint32_t k) : k_(k) {}

  // True if the bar moved.
  bool add(uint32_t slot, Range range) {
    if (!(range.high >= bar_)) return false;  // also drops NaN, which only damaged files can cause
    rows_.push_back({range.high, slot});
    if (rows_.size() >= next_cleanup_) clean_up();
    if (lows_.size() == k_ && range.low <= bar_) return false;
    if (lows_.size() == k_) {
      std::pop_heap(lows_.begin(), lows_.end(), std::greater<>());
      lows_.pop_back();
    }
    lows_.push_back(range.low);
    std::push_heap(lows_.begin(), lows_.end(), std::greater<>());
    if (lows_.size() == k_) bar_ = lows_.front();
    return lows_.size() == k_;
  }
  double bar() const { return bar_; }
  // Ordered as a heap: the row with the highest upper end is in front.
  std::vector<Candidate> take() {
    clean_up();
    std::make_heap(rows_.begin(), rows_.end(), lower_end_first);
    return std::move(rows_);
  }
  static bool lower_end_first(const Candidate& a, const Candidate& b) { return a.high < b.high; }

 private:
  void clean_up() {
    std::erase_if(rows_, [this](const Candidate& c) { return c.high < bar_; });
    next_cleanup_ = std::max<size_t>(4096, rows_.size() * 2);
  }

  const size_t k_;
  double bar_ = -std::numeric_limits<double>::infinity();  // the k-th best lower end so far
  std::vector<double> lows_;                               // the best k lower ends, the lowest in front
  std::vector<Candidate> rows_;
  size_t next_cleanup_ = 4096;
};

bool asked_to_stop(const SearchOptions& options) { return options.should_stop && options.should_stop(); }

SearchResult scan_full(const VectorSet& vectors, std::span<const float> query, const SearchOptions& options) {
  SearchResult result;
  TopK top(options);
  SlotBlocks blocks(vectors.count, options.allowed);
  Block block;
  while (const size_t n = blocks.next(block)) {
    for (size_t i = 0; i < n; ++i) top.add({block[i], full_score(vectors, query.data(), block[i])});
    result.full_checks += n;
    if (result.full_checks % kRowsPerQuestion == 0 && asked_to_stop(options)) {
      result.stopped = true;
      break;
    }
  }
  result.hits = top.take();
  return result;
}

SearchResult scan_codes(const VectorSet& vectors, const CodeSet& codes, std::span<const float> query,
                        const SearchOptions& options) {
  SearchResult result;
  const RangeFinder finder(codes, query);
  Candidates candidates(options.k);
  double reach = std::numeric_limits<double>::infinity();
  SlotBlocks blocks(vectors.count, options.allowed);
  Block block;
  while (const size_t n = blocks.next(block)) {
    for (size_t i = 0; i < n; ++i) {
      const RangeFinder::Row row = finder.row(block[i]);
      if (finder.out_of_reach(row, reach)) continue;
      if (candidates.add(block[i], finder.range(row))) reach = finder.reach(candidates.bar());
    }
    result.visited += n;
    if (result.visited % kRowsPerQuestion == 0 && asked_to_stop(options)) {
      result.stopped = true;
      break;
    }
  }
  TopK top(options);
  std::vector<Candidate> rows = candidates.take();
  // The best upper end comes first. When it is below the k-th full score, no later row can enter.
  while (!rows.empty() && rows.front().high >= static_cast<double>(top.entry_score())) {
    std::pop_heap(rows.begin(), rows.end(), Candidates::lower_end_first);
    const uint32_t slot = rows.back().slot;
    rows.pop_back();
    top.add({slot, full_score(vectors, query.data(), slot)});
    ++result.full_checks;
    if (result.stopped && result.full_checks >= options.k) break;
    if (!result.stopped && result.full_checks % kRowsPerQuestion == 0) result.stopped = asked_to_stop(options);
  }
  result.hits = top.take();
  return result;
}

}  // namespace

Result<SearchResult> scan(const VectorSet& vectors, const CodeSet* codes, std::span<const float> query,
                          const SearchOptions& options) {
  VW_TRY(check_search(vectors, codes, query, options));
  if (options.k == 0 || vectors.count == 0) return SearchResult{};
  // If every matching row is returned, codes cannot save any work.
  const uint32_t matches = options.allowed == nullptr ? vectors.count : options.allowed->count();
  if (codes == nullptr || matches <= options.k) return scan_full(vectors, query, options);
  return scan_codes(vectors, *codes, query, options);
}

}  // namespace vw::index
