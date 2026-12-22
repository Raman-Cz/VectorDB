// Data sets and a slow, plain reference for the tests of src/index.
#pragma once

#include <algorithm>
#include <cmath>
#include <functional>
#include <numbers>
#include <random>
#include <string>
#include <vector>

#include "index/index.h"
#include "index/kernels.h"
#include "test_util.h"

namespace vw::test {

using index::Metric;

inline constexpr Metric kMetrics[] = {Metric::kCosine, Metric::kDot, Metric::kL2};
inline constexpr uint64_t kNoLimit = ~uint64_t{0};

// The build without checkers can try more data. The race detector is optimized too, but slow.
#if defined(__has_feature)
#define VW_HAS_FEATURE(name) __has_feature(name)
#else
#define VW_HAS_FEATURE(name) 0
#endif
#if defined(NDEBUG) && !defined(__SANITIZE_THREAD__) && !VW_HAS_FEATURE(thread_sanitizer)
inline constexpr bool kFastBuild = true;
#else
inline constexpr bool kFastBuild = false;
#endif

// An error alone does not show that the right check refused the input, so the message counts too.
inline void check_refused(const Status& status, Code code, const std::string& reason) {
  CHECK_CODE(status, code);
  CHECK_MESSAGE(status.message().find(reason) != std::string::npos, status.to_string());
}

inline std::string name_of(Metric metric) {
  return metric == Metric::kCosine ? "cosine" : metric == Metric::kDot ? "dot" : "l2";
}

// The standard library gives different normal numbers on different systems. This one does not.
class Numbers {
 public:
  explicit Numbers(uint64_t seed) : random_(seed) {}
  double uniform() { return static_cast<double>(random_() >> 11) * 0x1p-53; }
  double normal() {
    return std::sqrt(-2 * std::log(1 - uniform())) * std::cos(2 * std::numbers::pi * uniform());
  }
  uint32_t below(uint32_t limit) { return static_cast<uint32_t>(random_() % limit); }

 private:
  std::mt19937_64 random_;
};

struct Data {
  uint32_t dim = 0;
  Metric metric = Metric::kCosine;
  std::vector<float> rows;
  std::vector<std::vector<float>> queries;
  uint32_t count() const { return static_cast<uint32_t>(rows.size() / dim); }
  index::VectorSet set() const { return {rows.data(), count(), dim, metric}; }
};

// Fills one vector. The number is the position of the vector; queries come after the rows.
using Shape = std::function<void(Numbers&, uint32_t, std::vector<double>&)>;

inline Data make_data(const Shape& shape, uint32_t count, uint32_t queries, uint32_t dim, Metric metric,
                      uint64_t seed) {
  Data data{dim, metric, {}, {}};
  Numbers numbers(seed);
  std::vector<double> wide(dim);
  for (uint32_t i = 0; i < count + queries; ++i) {
    shape(numbers, i, wide);
    std::vector<float> narrow(wide.begin(), wide.end());
    const std::vector<float> ready = must(index::prepare_vector(narrow, dim, metric));
    if (i < count) {
      data.rows.insert(data.rows.end(), ready.begin(), ready.end());
    } else {
      data.queries.push_back(ready);
    }
  }
  return data;
}

namespace shapes {

inline void random(Numbers& numbers, uint32_t, std::vector<double>& v) {
  for (double& x : v) x = numbers.normal();
}
// 20 groups. The centre of a group depends on its number only.
inline void clustered(Numbers& numbers, uint32_t, std::vector<double>& v) {
  Numbers centre(1000 + numbers.below(20));
  for (double& x : v) x = 3 * centre.normal() + 0.3 * numbers.normal();
}
inline void all_equal(Numbers&, uint32_t, std::vector<double>& v) {
  for (size_t i = 0; i < v.size(); ++i) v[i] = 0.1 * static_cast<double>(i + 1);
}
inline void outlier_dimension(Numbers& numbers, uint32_t, std::vector<double>& v) {
  random(numbers, 0, v);
  v[0] = 30 * numbers.normal();
}
inline void constant_added(Numbers& numbers, uint32_t, std::vector<double>& v) {
  for (double& x : v) x = 1000 + numbers.normal();
}
// Points in one city: degrees that differ from the second digit after the point.
inline void city(Numbers& numbers, uint32_t, std::vector<double>& v) {
  for (size_t i = 0; i < v.size(); ++i) v[i] = (i % 2 == 0 ? 12.97 : 77.59) + 0.05 * numbers.normal();
}
inline void uneven_lengths(Numbers& numbers, uint32_t, std::vector<double>& v) {
  const double length = std::pow(1000.0, numbers.uniform());
  for (double& x : v) x = length * numbers.normal();
}
// Few different vectors, so many scores are equal.
inline void many_ties(Numbers& numbers, uint32_t, std::vector<double>& v) {
  for (double& x : v) x = static_cast<double>(numbers.below(2)) + 1;
}
inline void tiny(Numbers& numbers, uint32_t, std::vector<double>& v) {
  for (double& x : v) x = 1e-22 * numbers.normal();
}
inline void huge(Numbers& numbers, uint32_t, std::vector<double>& v) {
  for (double& x : v) x = 1e16 * numbers.normal();
}

// Every second row is the same vector. The others are random.
inline void many_copies_of_one(Numbers& numbers, uint32_t position, std::vector<double>& v) {
  if (position % 2 == 0) {
    all_equal(numbers, position, v);
  } else {
    random(numbers, position, v);
  }
}
// Each vector comes from a list of 60, so each one has many copies.
inline void sixty_vectors(Numbers& numbers, uint32_t, std::vector<double>& v) {
  Numbers one(5000 + numbers.below(60));
  random(one, 0, v);
}

}  // namespace shapes

// The score with 64-bit numbers and the plainest possible loop.
inline double true_score(const index::VectorSet& set, const std::vector<float>& query, uint32_t slot) {
  double sum = 0;
  for (uint32_t i = 0; i < set.dim; ++i) {
    const double a = static_cast<double>(query[i]);
    const double b = static_cast<double>(set.at(slot)[i]);
    sum += set.metric == Metric::kL2 ? (a - b) * (a - b) : a * b;
  }
  return set.metric == Metric::kL2 ? -std::sqrt(sum) : sum;
}

// The share of the hits whose true score reaches the k-th best true score. `allowance` is how far
// a true score may be below it, for float rounding.
inline double recall_of(const index::VectorSet& set, const std::vector<float>& query,
                        const std::vector<index::Hit>& hits, const index::SearchOptions& options,
                        double allowance = 0) {
  std::vector<double> scores;
  for (uint32_t slot = 0; slot < set.count; ++slot) {
    if (options.allowed == nullptr || options.allowed->test(slot)) scores.push_back(true_score(set, query, slot));
  }
  const size_t expected = std::min<size_t>(options.k, scores.size());
  if (expected == 0) return hits.empty() ? 1 : 0;
  std::nth_element(scores.begin(), scores.begin() + static_cast<long>(expected) - 1, scores.end(), std::greater<>());
  const double bar = scores[expected - 1] - allowance;
  size_t good = 0;
  for (const index::Hit& hit : hits) good += true_score(set, query, hit.slot) >= bar ? 1U : 0U;
  return static_cast<double>(good) / static_cast<double>(expected);
}

inline bool same_hits(const std::vector<index::Hit>& a, const std::vector<index::Hit>& b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const index::Hit& x, const index::Hit& y) {
    return x.slot == y.slot && x.score == y.score;
  });
}

// The reference: every row with the same kernel, a full sort, and nothing else from src/index.
inline std::vector<index::Hit> plain_best(const index::VectorSet& set, const std::vector<float>& query,
                                          const index::SearchOptions& options) {
  std::vector<index::Hit> hits;
  for (uint32_t slot = 0; slot < set.count; ++slot) {
    if (options.allowed != nullptr && !options.allowed->test(slot)) continue;
    float score = set.metric == Metric::kL2
                      ? 0.0F - std::sqrt(index::squared_distance(query.data(), set.at(slot), set.dim))
                      : index::dot(query.data(), set.at(slot), set.dim);
    if (set.metric == Metric::kCosine) score = std::min(1.0F, std::max(-1.0F, score));
    hits.push_back({slot, score});
  }
  std::sort(hits.begin(), hits.end(), [&](const index::Hit& a, const index::Hit& b) {
    if (a.score != b.score) return a.score > b.score;
    return options.tie_before ? options.tie_before(a.slot, b.slot) : a.slot < b.slot;
  });
  if (hits.size() > options.k) hits.resize(options.k);
  return hits;
}

struct Built {
  Data data;
  index::CodeSet codes;
  index::Graph graph;
  index::SearchResult search(const std::vector<float>& query, uint32_t effort, const index::SearchOptions& options = {},
                      uint64_t limit = kNoLimit) const {
    return must(index::search_graph(graph, data.set(), codes, query, effort, limit, options));
  }
  double recall(uint32_t effort, const index::SearchOptions& options = {}) const {
    double sum = 0;
    for (const std::vector<float>& query : data.queries) {
      sum += recall_of(data.set(), query, search(query, effort, options).hits, options);
    }
    return sum / static_cast<double>(data.queries.size());
  }
};

// Small enough for the memory checker, large enough that an effort of 50 is not nearly a scan.
inline index::GraphParams small_params() {
  index::GraphParams params;
  params.links = 8;
  params.build_effort = 60;
  params.check_queries = 50;
  return params;
}

inline Built build(Data data, const index::GraphParams& params, unsigned workers = 0) {
  ThreadPool pool(workers);
  index::CodeSet codes = index::CodeSet::build(data.set(), pool);
  index::Graph graph = must(index::Graph::build(data.set(), codes, params, pool));
  return {std::move(data), std::move(codes), std::move(graph)};
}

inline Bytes stored(const index::Graph& graph) {
  ByteWriter out;
  graph.write(out);
  return out.take();
}

}  // namespace vw::test
