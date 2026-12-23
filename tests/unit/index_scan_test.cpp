#include <algorithm>
#include <atomic>
#include <thread>

#include "base/plant.h"
#include "index/kernels.h"
#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::CodeSet;
using index::GraphParams;
using index::Hit;
using index::SearchOptions;
using index::SearchResult;

namespace {

struct Named {
  const char* name;
  Shape shape;
};
const std::vector<Named> kShapes = {
    {"random", shapes::random},
    {"clustered", shapes::clustered},
    {"all rows equal", shapes::all_equal},
    {"one outlier dimension", shapes::outlier_dimension},
    {"a large constant added", shapes::constant_added},
    {"points in one city", shapes::city},
    {"lengths differ by a factor of 1000", shapes::uneven_lengths},
    {"many equal scores", shapes::many_ties},
    {"tiny numbers", shapes::tiny},
    {"huge numbers", shapes::huge},
};

// How far two true scores can be apart when their float scores are equal.
double rounding_allowance(const index::VectorSet& set, const std::vector<float>& query) {
  double longest = 0;
  const std::vector<float> zero(set.dim, 0.0F);
  const index::VectorSet lengths{set.data, set.count, set.dim, Metric::kL2};
  for (uint32_t slot = 0; slot < set.count; ++slot) longest = std::max(longest, -true_score(lengths, zero, slot));
  const index::VectorSet one{query.data(), 1, set.dim, Metric::kL2};
  const double length = -true_score(one, zero, 0);
  const double size = set.metric == Metric::kL2 ? longest + length : longest * length;
  return 2 * index::rounding_factor(set.dim) * size + 2 * std::sqrt(index::underflow_error(set.dim));
}

void check_exact(const Data& data, const CodeSet& codes, const SearchOptions& options) {
  for (const std::vector<float>& query : data.queries) {
    const SearchResult by_codes = must(index::scan(data.set(), &codes, query, options));
    const SearchResult in_full = must(index::scan(data.set(), nullptr, query, options));
    CHECK(same_hits(by_codes.hits, in_full.hits));
    CHECK_FALSE(by_codes.stopped);
    const uint32_t matches = options.allowed == nullptr ? data.count() : options.allowed->count();
    CHECK(in_full.hits.size() == std::min(options.k, matches));
    CHECK(in_full.full_checks == (options.k == 0 ? 0 : matches));
    CHECK(recall_of(data.set(), query, in_full.hits, options, rounding_allowance(data.set(), query)) == 1.0);
    for (const Hit& hit : by_codes.hits) CHECK((options.allowed == nullptr || options.allowed->test(hit.slot)));
  }
}

}  // namespace

TEST_CASE("a scan with codes returns the same rows and scores as a full comparison") {
  ThreadPool pool(0);
  const uint64_t seed = seed_or(11);
  CAPTURE(seed);
  for (const Named& shape : kShapes) {
    for (const Metric metric : kMetrics) {
      for (const uint32_t dim : {1U, 3U, 17U, 768U}) {
        const Data data = make_data(shape.shape, dim == 768 ? 300 : 1000, 4, dim, metric, seed + dim);
        CAPTURE(shape.name);
        CAPTURE(name_of(metric));
        CAPTURE(dim);
        const CodeSet codes = CodeSet::build(data.set(), pool);
        for (const uint32_t k : {1U, 10U}) {
          SearchOptions options;
          options.k = k;
          check_exact(data, codes, options);
        }
      }
    }
  }
}

TEST_CASE("a scan is exact for 0 rows, 1 row, k above the row count, and k of 0") {
  ThreadPool pool(0);
  for (const Metric metric : kMetrics) {
    CAPTURE(name_of(metric));
    for (const uint32_t count : {0U, 1U, 2U, 63U, 64U, 65U}) {
      CAPTURE(count);
      const Data data = make_data(shapes::random, count, 3, 5, metric, seed_or(12));
      const CodeSet codes = CodeSet::build(data.set(), pool);
      for (const uint32_t k : {0U, 1U, 10U, 1000U, 4000000000U}) {
        SearchOptions options;
        options.k = k;
        check_exact(data, codes, options);
      }
    }
  }
}

TEST_CASE("a filter decides which rows a scan may return") {
  ThreadPool pool(0);
  const uint64_t seed = seed_or(13);
  Numbers numbers(seed);
  for (const Metric metric : kMetrics) {
    const Data data = make_data(shapes::clustered, 1000, 5, 24, metric, seed);
    const CodeSet codes = CodeSet::build(data.set(), pool);
    Bitmap one(1000);
    one.set(999);
    Bitmap some(1000);
    for (uint32_t i = 0; i < 1000; ++i) {
      if (numbers.below(7) == 0) some.set(i);
    }
    for (const Bitmap& allowed : {Bitmap(1000), one, some, Bitmap(1000, true)}) {
      CAPTURE(name_of(metric));
      CAPTURE(allowed.count());
      SearchOptions options;
      options.allowed = &allowed;
      check_exact(data, codes, options);
    }
  }
}

TEST_CASE("equal scores are ordered by the rule of the caller") {
  ThreadPool pool(0);
  const Data data = make_data(shapes::many_ties, 500, 5, 3, Metric::kL2, seed_or(14));
  const CodeSet codes = CodeSet::build(data.set(), pool);
  SearchOptions options;
  options.tie_before = [](uint32_t a, uint32_t b) { return a > b; };
  check_exact(data, codes, options);
  const SearchResult result = must(index::scan(data.set(), &codes, data.queries[0], options));
  for (size_t i = 1; i < result.hits.size(); ++i) {
    const Hit& before = result.hits[i - 1];
    const Hit& after = result.hits[i];
    CHECK((before.score > after.score || (before.score == after.score && before.slot > after.slot)));
  }
}

// The codes of this data have no error at all: each row is the mean plus a code times a power of
// two. Only the rounding of the final float score is left, and it is larger than the difference
// between two rows, because the mean is far away.
TEST_CASE("rows that differ less than the float rounding are ranked by their float score") {
  constexpr uint32_t kDim = 64;
  constexpr uint32_t kPairs = 1000;
  constexpr double kStep = 0x1p-13;
  Numbers numbers(seed_or(15));
  Data data{kDim, Metric::kDot, {}, {}};
  for (uint32_t pair = 0; pair < kPairs; ++pair) {
    std::vector<double> code(kDim);
    for (double& c : code) c = static_cast<double>(numbers.below(255)) - 127;
    code[pair % kDim] = 127;
    for (const double sign : {1.0, -1.0}) {
      for (const double c : code) data.rows.push_back(static_cast<float>(1000 + sign * c * kStep));
    }
  }
  for (int i = 0; i < 20; ++i) {
    std::vector<float> query(kDim);
    for (float& x : query) x = static_cast<float>(static_cast<int>(numbers.below(255)) - 127);
    query[0] = 127;
    data.queries.push_back(query);
  }
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  CHECK(codes.mean == std::vector<float>(kDim, 1000.0F));
  CHECK(*std::max_element(codes.errors.begin(), codes.errors.end()) < 1e-12F);
  for (const std::vector<float>& query : data.queries) {
    const SearchResult by_codes = must(index::scan(data.set(), &codes, query, {}));
    const SearchResult in_full = must(index::scan(data.set(), nullptr, query, {}));
    CHECK(same_hits(by_codes.hits, in_full.hits));
  }
}

// The engine stores unit vectors for cosine. The codes measure this instead of trusting it.
TEST_CASE("a cosine scan is exact even if the stored rows are not unit vectors") {
  Data data = make_data(shapes::random, 1000, 10, 6, Metric::kDot, seed_or(20));
  data.metric = Metric::kCosine;
  for (std::vector<float>& query : data.queries) {
    for (float& x : query) x /= 20;  // scores above 1 would be cut, and the order would be lost
  }
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  CHECK(codes.unit_error > 1);
  check_exact(data, codes, {});
}

// Such rows can have products far above 1 or below -1. All of them are cut to the same score, so
// the rule of the caller must order rows whose products differ.
TEST_CASE("cosine scores that are cut to 1 or -1 are ties, with codes and without") {
  const auto one_side = [](Numbers& numbers, uint32_t, std::vector<double>& v) {
    for (double& x : v) x = 2 + 0.1 * numbers.normal();
  };
  Data data = make_data(one_side, 500, 4, 6, Metric::kDot, seed_or(92));
  data.metric = Metric::kCosine;
  for (float& x : data.queries[2]) x = -x;
  for (float& x : data.queries[3]) x = -x;
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  for (const std::vector<float>& query : data.queries) {
    SearchOptions options;
    options.tie_before = [](uint32_t a, uint32_t b) { return (a ^ 341) < (b ^ 341); };
    const std::vector<Hit> expected = plain_best(data.set(), query, options);
    CHECK(expected.front().slot == 341);
    CHECK(same_hits(must(index::scan(data.set(), &codes, query, options)).hits, expected));
    CHECK(same_hits(must(index::scan(data.set(), nullptr, query, options)).hits, expected));
  }
}

TEST_CASE("codes save most of the full comparisons on ordinary data") {
  ThreadPool pool(0);
  for (const Metric metric : kMetrics) {
    const Data data = make_data(shapes::random, 5000, 10, 64, metric, seed_or(16));
    const CodeSet codes = CodeSet::build(data.set(), pool);
    for (const std::vector<float>& query : data.queries) {
      const SearchResult result = must(index::scan(data.set(), &codes, query, {}));
      CHECK(result.visited == 5000);
      CHECK(result.full_checks >= 10);
      CHECK(result.full_checks < 250);
    }
  }
}

TEST_CASE("should_stop ends a scan early, and the result says so") {
  ThreadPool pool(0);
  const Data data = make_data(shapes::random, 20000, 1, 4, Metric::kL2, seed_or(17));
  const CodeSet codes = CodeSet::build(data.set(), pool);
  for (const CodeSet* used : {&codes, static_cast<const CodeSet*>(nullptr)}) {
    int questions = 0;
    SearchOptions options;
    options.should_stop = [&] { return ++questions == 2; };
    const SearchResult result = must(index::scan(data.set(), used, data.queries[0], options));
    CHECK(result.stopped);
    CHECK(result.visited + result.full_checks < 10000);
    CHECK(result.hits.size() == 10);
    options.should_stop = [] { return false; };
    CHECK_FALSE(must(index::scan(data.set(), used, data.queries[0], options)).stopped);
  }
}

TEST_CASE("a scan refuses a query, codes or a filter that do not fit the vectors") {
  ThreadPool pool(0);
  for (const Metric metric : kMetrics) {
    CAPTURE(name_of(metric));
    const Data data = make_data(shapes::random, 70, 1, 20, metric, seed_or(19));
    const CodeSet codes = CodeSet::build(data.set(), pool);
    const auto status = [&](const CodeSet* used, const std::vector<float>& query, const Bitmap* allowed) {
      SearchOptions options;
      options.allowed = allowed;
      return index::scan(data.set(), used, query, options).status();
    };
    for (const CodeSet* used : {&codes, static_cast<const CodeSet*>(nullptr)}) {
      for (const size_t size : {size_t{19}, size_t{21}, size_t{0}, size_t{200}}) {
        CAPTURE(size);
        check_refused(status(used, std::vector<float>(size, 0.5F), nullptr), Code::kInvalidArgument,
                      "the query has " + std::to_string(size) + " numbers");
      }
      for (const uint32_t size : {69U, 71U}) {
        const Bitmap allowed(size, true);
        check_refused(status(used, data.queries[0], &allowed), Code::kInvalidArgument,
                      "the filter covers " + std::to_string(size) + " rows");
      }
      CHECK_CODE(status(used, data.queries[0], nullptr), Code::kOk);
    }
    const Metric other = metric == Metric::kL2 ? Metric::kDot : Metric::kL2;
    for (const Data& wrong : {make_data(shapes::random, 69, 0, 20, metric, 1),
                              make_data(shapes::random, 70, 0, 19, metric, 1),
                              make_data(shapes::random, 70, 0, 20, other, 1)}) {
      const CodeSet wrong_codes = CodeSet::build(wrong.set(), pool);
      check_refused(status(&wrong_codes, data.queries[0], nullptr), Code::kInvalidArgument, "the codes have");
    }
  }
}

TEST_CASE("many threads can scan the same codes") {
  ThreadPool pool(0);
  const Data data = make_data(shapes::random, 2000, 4, 16, Metric::kDot, seed_or(18));
  const CodeSet codes = CodeSet::build(data.set(), pool);
  std::vector<SearchResult> expected;
  for (const std::vector<float>& query : data.queries) {
    expected.push_back(must(index::scan(data.set(), &codes, query, {})));
  }
  std::atomic<int> wrong{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 6; ++t) {
    readers.emplace_back([&] {
      for (size_t i = 0; i < 40; ++i) {
        const size_t q = i % expected.size();
        const Result<SearchResult> result = index::scan(data.set(), &codes, data.queries[q], {});
        if (!result.ok() || !same_hits(result->hits, expected[q].hits)) ++wrong;
      }
    });
  }
  for (std::thread& reader : readers) reader.join();
  CHECK(wrong == 0);
}

// One number of 1e8 moves the mean, and the codes of all rows become nearly equal. A scan with
// them must stay exact, and it must not take more full comparisons than there are rows.
#if defined(VW_TEST_HOOKS)  // it counts with probes, and a release has none
TEST_CASE("a scan whose codes say nothing compares in slot order and stays exact") {
  ThreadPool pool(0);
  for (const Metric metric : {Metric::kDot, Metric::kL2}) {
    CAPTURE(name_of(metric));
    Data data = make_data(shapes::random, 3000, 5, 24, metric, seed_or(91));
    data.rows[24 * 1234 + 5] = 1e8F;
    const CodeSet codes = CodeSet::build(data.set(), pool);
    Bitmap some(3000);
    for (uint32_t slot = 0; slot < 3000; slot += 3) some.set(slot);
    hooks::reset_probes();
    for (const std::vector<float>& query : data.queries) {
      for (const Bitmap* allowed : {static_cast<const Bitmap*>(nullptr), static_cast<const Bitmap*>(&some)}) {
        SearchOptions options;
        options.allowed = allowed;
        const SearchResult result = must(index::scan(data.set(), &codes, query, options));
        CHECK(same_hits(result.hits, plain_best(data.set(), query, options)));
        CHECK(result.full_checks <= (allowed == nullptr ? 3000 : 1000));
      }
    }
    CHECK(hooks::probe_count("index.scan_in_slot_order") == 10);
  }
  // Ordinary data still goes through the few best candidates.
  const Data data = make_data(shapes::random, 3000, 1, 24, Metric::kL2, seed_or(91));
  const CodeSet codes = CodeSet::build(data.set(), pool);
  hooks::reset_probes();
  CHECK(must(index::scan(data.set(), &codes, data.queries[0], {})).full_checks < 600);
  CHECK(hooks::probe_count("index.scan_in_slot_order") == 0);
}
#endif

// Rounding makes the product of a unit vector with itself up to 1.0000001.
TEST_CASE("a cosine score is never above 1 or below -1, and rows cut to 1 are ties") {
  ThreadPool pool(0);
  Data data = make_data(shapes::random, 300, 0, 50, Metric::kCosine, 1);
  float highest = -1;
  float lowest = 1;
  for (uint32_t slot = 0; slot < data.count(); ++slot) {
    std::vector<float> query(data.set().at(slot), data.set().at(slot) + 50);
    highest = std::max(highest, must(index::scan(data.set(), nullptr, query, {})).hits.front().score);
    for (float& x : query) x = -x;
    SearchOptions all;
    all.k = 300;
    lowest = std::min(lowest, must(index::scan(data.set(), nullptr, query, all)).hits.back().score);
  }
  CHECK(highest == 1.0F);
  CHECK(lowest == -1.0F);

  // Rows that differ from one vector by one float step. Before the cut their scores differ, after it
  // many of them are 1, and then the rule of the caller orders them, with codes and without.
  Data near{50, Metric::kCosine, {}, {}};
  const std::vector<float> one(data.rows.begin(), data.rows.begin() + 50);
  for (uint32_t row = 0; row < 200; ++row) {
    std::vector<float> v = one;
    v[row % 50] = std::nextafter(v[row % 50], row % 2 == 0 ? 2.0F : -2.0F);
    near.rows.insert(near.rows.end(), v.begin(), v.end());
  }
  const CodeSet codes = CodeSet::build(near.set(), pool);
  uint32_t wrong = 0;
  for (uint32_t twist = 0; twist < 64; ++twist) {
    SearchOptions options;
    options.k = 5;
    options.tie_before = [twist](uint32_t a, uint32_t b) { return (a ^ twist) < (b ^ twist); };
    const std::vector<float> query(near.set().at(twist), near.set().at(twist) + 50);
    const std::vector<Hit> expected = plain_best(near.set(), query, options);
    if (!same_hits(must(index::scan(near.set(), &codes, query, options)).hits, expected)) ++wrong;
    if (!same_hits(must(index::scan(near.set(), nullptr, query, options)).hits, expected)) ++wrong;
  }
  CHECK(wrong == 0);
}

// Each loop over rows has to ask. The rows that lie between two questions show a loop that does not.
TEST_CASE("should_stop is asked in every loop of a scan and of a graph search") {
  ThreadPool pool(0);
  constexpr uint32_t kRows = 4500;
  const Data ordinary = make_data(shapes::random, kRows, 1, 4, Metric::kL2, 1);
  const Data copies = make_data(shapes::all_equal, kRows, 1, 4, Metric::kL2, 1);
  Data useless_codes = ordinary;
  useless_codes.rows[7] = 1e8F;
  Bitmap last(kRows);
  last.set(kRows - 1);

  struct Loop {
    const char* name;
    const Data& data;
    const Bitmap* allowed;
    bool codes;
    bool graph;
    uint32_t rows;  // that the loops look at
  };
  for (const Loop& loop : {Loop{"full scan", ordinary, nullptr, false, false, kRows},
                           Loop{"scan by codes", ordinary, nullptr, true, false, kRows},
                           Loop{"candidates in slot order", useless_codes, nullptr, true, false, 2 * kRows},
                           Loop{"rows of one node", copies, nullptr, true, true, kRows},
                           Loop{"filter on the rows of one node", copies, &last, true, true, 2 * kRows}}) {
    CAPTURE(loop.name);
    GraphParams params;
    params.links = 4;  // the graph of ordinary data is not used here, so it can be a poor one
    params.build_effort = 5;
    params.check_queries = 1;
    const Built built = build(loop.data, params);
    const auto run = [&](uint32_t stop_at) {
      uint32_t asked = 0;
      SearchOptions options;
      options.allowed = loop.allowed;
      options.should_stop = [&asked, stop_at] { return ++asked == stop_at; };
      const std::vector<float>& query = loop.data.queries[0];
      const SearchResult result =
          loop.graph ? built.search(query, 10, options)
                     : must(index::scan(loop.data.set(), loop.codes ? &built.codes : nullptr, query, options));
      CHECK(result.stopped == (stop_at <= asked));
      return asked;
    };
    const uint32_t questions = run(UINT32_MAX);
    REQUIRE(questions >= loop.rows / 1100);
    // Whenever the answer is "stop", nobody asks again.
    for (uint32_t at = 1; at <= questions; ++at) CHECK(run(at) == at);
  }
}
