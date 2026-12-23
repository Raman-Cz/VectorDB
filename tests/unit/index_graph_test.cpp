#include <algorithm>

#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::CodeSet;
using index::Graph;
using index::GraphParams;
using index::Hit;
using index::SearchOptions;
using index::SearchResult;

TEST_CASE("a graph finds nearly all of the best rows for each metric") {
  for (const Metric metric : kMetrics) {
    std::vector<Shape> kinds = {shapes::random};
    if (metric != Metric::kDot) kinds.push_back(shapes::clustered);  // for kDot see the next test
    for (const Shape& shape : kinds) {
      CAPTURE(name_of(metric));
      const Built built = build(make_data(shape, 2000, 30, 12, metric, seed_or(31)), small_params());
      CHECK(built.graph.nodes() == 2000);
      CHECK(built.graph.trusted());
      CHECK(built.graph.checked_recall() >= 0.95F);
      CHECK(built.recall(100) >= 0.95);
      for (const std::vector<float>& query : built.data.queries) {
        const SearchResult result = built.search(query, 100);
        CHECK(result.visited < 2000);
        CHECK(result.full_checks == 100);
        CHECK_FALSE(result.gave_up);
        CHECK_FALSE(result.stopped);
      }
    }
  }
}

// The weakest case that we know: the best rows for a query can lie in several groups that have few
// links between them. Over 12 builds with 5,000 rows the mean recall was 0.945.
TEST_CASE("the dot product on separate groups gives good answers, or the graph is not trusted") {
  const Built built = build(make_data(shapes::clustered, 2000, 200, 12, Metric::kDot, seed_or(31)), {});
  const double recall = built.recall(100);
  CAPTURE(recall);
  CAPTURE(built.graph.checked_recall());
  CHECK((recall >= 0.9 || !built.graph.trusted()));
}

TEST_CASE("a graph gives the same scores as a scan") {
  for (const Metric metric : kMetrics) {
    const Built built = build(make_data(shapes::random, 500, 10, 7, metric, seed_or(32)), small_params());
    for (const std::vector<float>& query : built.data.queries) {
      // An effort above the row count makes the walk complete, so even the order must be equal.
      const SearchResult walked = built.search(query, 1000);
      CHECK(walked.hits.size() == 10);
      CHECK(same_hits(walked.hits, must(index::scan(built.data.set(), &built.codes, query, {})).hits));
    }
  }
}

TEST_CASE("many copies of a vector share one node and do not trap the search") {
  for (const Metric metric : kMetrics) {
    CAPTURE(name_of(metric));
    const Built one = build(make_data(shapes::many_copies_of_one, 3000, 20, 12, metric, seed_or(33)), small_params());
    CHECK(one.graph.nodes() == 1501);
    CHECK(one.recall(60) >= 0.95);
    CHECK(one.graph.trusted());

    const Built sixty = build(make_data(shapes::sixty_vectors, 3000, 10, 12, metric, seed_or(34)), small_params());
    CHECK(sixty.graph.nodes() == 60);
    CHECK(sixty.recall(30) == 1.0);
  }
}

TEST_CASE("copies are ordered by the rule of the caller, and a filter picks among them") {
  const Built built = build(make_data(shapes::all_equal, 200, 1, 5, Metric::kDot, 1), small_params());
  CHECK(built.graph.nodes() == 1);
  SearchOptions options;
  options.k = 3;
  options.tie_before = [](uint32_t a, uint32_t b) { return a > b; };
  const auto slots = [&] {
    std::vector<uint32_t> result;
    for (const Hit& hit : built.search(built.data.queries[0], 10, options).hits) result.push_back(hit.slot);
    return result;
  };
  CHECK(slots() == std::vector<uint32_t>{199, 198, 197});
  Bitmap allowed(200);
  allowed.set(7);
  allowed.set(150);
  options.allowed = &allowed;
  CHECK(slots() == std::vector<uint32_t>{150, 7});
}

TEST_CASE("the dot product works when lengths differ by a factor of 1000") {
  for (uint64_t seed = 0; seed < 3; ++seed) {
    const Built built =
        build(make_data(shapes::uneven_lengths, 2000, 30, 12, Metric::kDot, seed_or(35) + seed), small_params());
    CHECK(built.graph.trusted());
    CHECK(built.recall(100) >= 0.95);
  }
}

TEST_CASE("a graph with poor recall is not trusted") {
  GraphParams poor;
  poor.links = 4;
  poor.build_effort = 10;
  poor.check_queries = 50;
  for (const Metric metric : kMetrics) {
    CAPTURE(name_of(metric));
    const Built built = build(make_data(shapes::random, 3000, 30, 40, metric, seed_or(36)), poor);
    CHECK(built.recall(100) < 0.9);
    CHECK(built.graph.checked_recall() < 0.95F);
    CHECK_FALSE(built.graph.trusted());
  }
  // Whatever the data is: the answers of a scan, or a graph that says it is not good. The scan
  // decides here and not the 64-bit score: some of this data has cosines that differ by less than
  // a float can hold, and then a scan finds only 7 of the true 10 as well.
  for (const Shape& shape : {Shape(shapes::outlier_dimension), Shape(shapes::constant_added), Shape(shapes::city),
                             Shape(shapes::uneven_lengths), Shape(shapes::many_ties), Shape(shapes::tiny),
                             Shape(shapes::huge)}) {
    for (const Metric metric : kMetrics) {
      GraphParams params = small_params();
      params.check_queries = 200;  // with 50 checks and 20 queries, chance alone moves both numbers by 0.05
      const Built built = build(make_data(shape, 1000, 100, 16, metric, seed_or(37)), params);
      CAPTURE(name_of(metric));
      CAPTURE(built.graph.checked_recall());
      double recall = 0;
      for (const std::vector<float>& query : built.data.queries) {
        const std::vector<Hit> best = must(index::scan(built.data.set(), nullptr, query, {})).hits;
        for (const Hit& hit : built.search(query, 100).hits) recall += hit.score >= best.back().score ? 0.001 : 0;
      }
      CAPTURE(recall);
      CHECK((recall >= 0.9 || !built.graph.trusted()));
    }
  }
}

TEST_CASE("the list of allowed rows decides when a filtered search stops") {
  for (const Metric metric : kMetrics) {
    CAPTURE(name_of(metric));
    const Built built = build(make_data(shapes::random, 2500, 15, 12, metric, seed_or(39)), small_params());
    Numbers numbers(seed_or(40));
    Bitmap few(2500);
    Bitmap one(2500);
    one.set(numbers.below(2500));
    for (uint32_t slot = 0; slot < 2500; ++slot) {
      if (numbers.below(20) == 0) few.set(slot);
    }
    SearchOptions options;
    for (const Bitmap& allowed : {few, one, Bitmap(2500), Bitmap(2500, true)}) {
      CAPTURE(allowed.count());
      options.allowed = &allowed;
      CHECK(built.recall(60, options) >= 0.95);
      for (const Hit& hit : built.search(built.data.queries[0], 60, options).hits) CHECK(allowed.test(hit.slot));
    }
  }
}

TEST_CASE("a search gives up at the work limit and never passes it") {
  const Built built = build(make_data(shapes::random, 3000, 5, 12, Metric::kCosine, seed_or(41)), small_params());
  Bitmap none(3000);
  SearchOptions options;
  options.allowed = &none;
  for (const std::vector<float>& query : built.data.queries) {
    for (const uint64_t limit : {0U, 1U, 5U, 100U, 1000U}) {
      const SearchResult result = built.search(query, 100, options, limit);
      CHECK(result.gave_up);
      CHECK(result.visited <= limit);
      CHECK(result.hits.empty());
    }
    const SearchResult complete = built.search(query, 100, options, 10000);
    CHECK_FALSE(complete.gave_up);
    CHECK(complete.visited >= 3000);
    // The limit is exact: with the work that the search needs it ends, with one less it gives up.
    CHECK_FALSE(built.search(query, 100, options, complete.visited).gave_up);
    CHECK(built.search(query, 100, options, complete.visited - 1).gave_up);
  }
}

TEST_CASE("should_stop ends a graph search early, and the result says so") {
  const Built built = build(make_data(shapes::random, 3000, 1, 12, Metric::kL2, seed_or(42)), small_params());
  SearchOptions options;
  options.should_stop = [] { return true; };
  const SearchResult stopped = built.search(built.data.queries[0], 500, options);
  CHECK(stopped.stopped);
  CHECK_FALSE(stopped.gave_up);
  CHECK(stopped.hits.size() == 10);
  options.should_stop = [] { return false; };
  const SearchResult complete = built.search(built.data.queries[0], 500, options);
  CHECK_FALSE(complete.stopped);
  CHECK(stopped.visited < complete.visited);
}

TEST_CASE("graphs of 0, 1, 2 and 3 rows work") {
  for (const Metric metric : kMetrics) {
    for (const uint32_t count : {0U, 1U, 2U, 3U}) {
      CAPTURE(count);
      const Built built = build(make_data(shapes::random, count, 2, 4, metric, seed_or(43)), small_params());
      CHECK(built.graph.trusted());
      for (const uint32_t k : {0U, 1U, 10U, 4000000000U}) {
        SearchOptions options;
        options.k = k;
        CHECK(built.search(built.data.queries[0], 1, options).hits.size() == std::min(k, count));
      }
      const Graph back = must(Graph::read(stored(built.graph), built.codes));
      CHECK(back.nodes() == count);
    }
  }
}

TEST_CASE("a graph refuses a query, codes, a filter or vectors that do not fit") {
  const Built built = build(make_data(shapes::random, 70, 1, 20, Metric::kDot, seed_or(47)), small_params());
  ThreadPool pool(0);
  const auto status = [&](const Data& data, const CodeSet& codes, const std::vector<float>& query,
                          const Bitmap* allowed) {
    SearchOptions options;
    options.allowed = allowed;
    return index::search_graph(built.graph, data.set(), codes, query, 10, kNoLimit, options).status();
  };
  const std::vector<float>& query = built.data.queries[0];
  CHECK_CODE(status(built.data, built.codes, query, nullptr), Code::kOk);
  for (const size_t size : {size_t{19}, size_t{21}, size_t{0}, size_t{200}}) {
    check_refused(status(built.data, built.codes, std::vector<float>(size, 0.5F), nullptr), Code::kInvalidArgument,
                  "the query has " + std::to_string(size) + " numbers");
  }
  for (const uint32_t size : {69U, 71U}) {
    const Bitmap allowed(size, true);
    check_refused(status(built.data, built.codes, query, &allowed), Code::kInvalidArgument, "the filter covers");
    // Vectors and codes that fit each other, but not the graph.
    const Data other = make_data(shapes::random, size, 0, 20, Metric::kDot, 1);
    check_refused(status(other, CodeSet::build(other.set(), pool), query, nullptr), Code::kInvalidArgument,
                  "the graph has 70 rows");
  }
  for (const Data& wrong : {make_data(shapes::random, 69, 0, 20, Metric::kDot, 1),
                            make_data(shapes::random, 70, 0, 19, Metric::kDot, 1),
                            make_data(shapes::random, 70, 0, 20, Metric::kL2, 1)}) {
    const CodeSet codes = CodeSet::build(wrong.set(), pool);
    check_refused(status(built.data, codes, query, nullptr), Code::kInvalidArgument, "the codes have");
    check_refused(Graph::build(built.data.set(), codes, {}, pool).status(), Code::kInvalidArgument, "the codes have");
  }
  // Vectors with the same row count, but another dimension or metric.
  for (const Data& other : {make_data(shapes::random, 70, 1, 19, Metric::kDot, 1),
                            make_data(shapes::random, 70, 1, 20, Metric::kL2, 1)}) {
    check_refused(status(other, CodeSet::build(other.set(), pool), other.queries[0], nullptr), Code::kInvalidArgument,
                  "the graph has 70 rows of 20 numbers");
  }
}
