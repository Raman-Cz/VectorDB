#include <algorithm>
#include <cmath>

#include "base/check.h"
#include "base/plant.h"
#include "text/text.h"

namespace vw::text {
namespace {

constexpr double kK1 = 1.2;
constexpr double kB = 0.75;

Status check_parts(const std::vector<Part>& parts) {
  for (const Part& part : parts) {
    if (part.source == nullptr) return invalid("text search: a part has no source");
    const uint32_t rows = part.source->row_count();
    if (part.visible.size() == rows && part.allowed.size() == rows) continue;
    if (VW_PLANT("text.part_sizes_not_checked")) continue;
    return invalid("text search: a bitmap has another size than its source");
  }
  return {};
}

// Adds the allowed rows with this word to `matches`. Returns how many visible rows hold the word.
uint64_t collect(const Part& part, const std::string& word, bool count_deleted, std::vector<Posting>& matches) {
  uint64_t rows = 0;
  matches.clear();
  part.source->visit(word, [&](const Posting& posting) {
    const bool is_visible = part.visible.test(posting.row);
    if (is_visible || count_deleted) ++rows;
    if (is_visible && part.allowed.test(posting.row)) matches.push_back(posting);
  });
  return rows;
}

// Keeps the best k hits. The worst of them is at the front of the heap.
class BestHits {
 public:
  BestHits(uint32_t k, const std::function<bool(const Hit&, const Hit&)>& tie_before)
      : k_(k), before_{&tie_before, VW_PLANT("text.ties_not_ordered")} {}

  void add(const Hit& hit) {
    if (hits_.size() == k_) {
      if (k_ == 0 || !before_(hit, hits_.front())) return;
      std::pop_heap(hits_.begin(), hits_.end(), before_);
      hits_.pop_back();
    }
    hits_.push_back(hit);
    std::push_heap(hits_.begin(), hits_.end(), before_);
  }

  std::vector<Hit> finish() {
    std::sort_heap(hits_.begin(), hits_.end(), before_);
    return std::move(hits_);
  }

 private:
  struct Before {
    const std::function<bool(const Hit&, const Hit&)>* tie_before;
    bool ignore_ties;
    bool operator()(const Hit& a, const Hit& b) const {
      if (a.score != b.score) return a.score > b.score;
      return !ignore_ties && (*tie_before)(a, b);
    }
  };
  uint32_t k_;
  Before before_;
  std::vector<Hit> hits_;
};

}  // namespace

Result<TextResult> search(const std::vector<Part>& parts, const Totals& totals,
                          const std::vector<std::string>& query_words, uint32_t k,
                          const std::function<bool(const Hit&, const Hit&)>& tie_before,
                          const std::function<bool()>& should_stop) {
  VW_TRY(check_parts(parts));
  VW_CHECK(tie_before != nullptr && should_stop != nullptr);
  const bool count_deleted = VW_PLANT("text.deleted_rows_counted");
  // A sum of floats depends on its order. Sorted words give each row the same order in every part.
  std::vector<std::string> words = query_words;
  std::sort(words.begin(), words.end());
  if (!VW_PLANT("text.repeated_words_counted")) words.erase(std::unique(words.begin(), words.end()), words.end());

  TextResult result;
  std::vector<std::vector<double>> scores;
  for (const Part& part : parts) {
    result.found.emplace_back(part.visible.size());
    scores.emplace_back(part.visible.size());
  }
  const auto row_total = static_cast<double>(totals.rows);
  const double average = static_cast<double>(totals.words) / std::max(row_total, 1.0);

  std::vector<std::vector<Posting>> matches(parts.size());
  for (const std::string& word : words) {
    uint64_t rows_with_word = 0;
    for (size_t p = 0; p < parts.size() && !result.stopped; ++p) {
      result.stopped = should_stop();
      if (!result.stopped) rows_with_word += collect(parts[p], word, count_deleted, matches[p]);
    }
    if (result.stopped) break;  // the count of this word is not complete, so it gives no score
    const auto n = static_cast<double>(rows_with_word);
    const double idf = std::log(1.0 + (row_total - n + 0.5) / (n + 0.5));
    for (size_t p = 0; p < parts.size(); ++p) {
      for (const Posting& posting : matches[p]) {
        const double count = posting.count;
        const double length = parts[p].source->length_of(posting.row);
        scores[p][posting.row] += idf * count * (kK1 + 1.0) / (count + kK1 * (1.0 - kB + kB * length / average));
        result.found[p].set(posting.row);
      }
    }
  }

  BestHits best(k, tie_before);
  for (uint32_t p = 0; p < parts.size(); ++p) {
    result.found[p].for_each([&](uint32_t row) { best.add({p, row, static_cast<float>(scores[p][row])}); });
  }
  result.hits = best.finish();
  return result;
}

}  // namespace vw::text
