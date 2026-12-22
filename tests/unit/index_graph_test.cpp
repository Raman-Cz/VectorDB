#include <atomic>
#include <chrono>
#include <limits>
#include <thread>

#include "index/scratch.h"
#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::CodeSet;
using index::Graph;
using index::GraphParams;
using index::Hit;
using index::SearchOptions;
using index::SearchResult;

namespace {

constexpr Metric kMetrics[] = {Metric::kCosine, Metric::kDot, Metric::kL2};
constexpr uint64_t kNoLimit = ~uint64_t{0};

struct Built {
  Data data;
  CodeSet codes;
  Graph graph;
  SearchResult search(const std::vector<float>& query, uint32_t effort, const SearchOptions& options = {},
                      uint64_t limit = kNoLimit) const {
    return must(index::search_graph(graph, data.set(), codes, query, effort, limit, options));
  }
  double recall(uint32_t effort, const SearchOptions& options = {}) const {
    double sum = 0;
    for (const std::vector<float>& query : data.queries) {
      sum += recall_of(data.set(), query, search(query, effort, options).hits, options);
    }
    return sum / static_cast<double>(data.queries.size());
  }
};

// Small enough for the memory checker, large enough that an effort of 50 is not nearly a scan.
GraphParams small_params() {
  GraphParams params;
  params.links = 8;
  params.build_effort = 60;
  params.check_queries = 50;
  return params;
}

Built build(Data data, const GraphParams& params, unsigned workers = 0) {
  ThreadPool pool(workers);
  CodeSet codes = CodeSet::build(data.set(), pool);
  Graph graph = must(Graph::build(data.set(), codes, params, pool));
  return {std::move(data), std::move(codes), std::move(graph)};
}

Bytes stored(const Graph& graph) {
  ByteWriter out;
  graph.write(out);
  return out.take();
}

}  // namespace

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
        CHECK(result.full_checks >= 100);
        CHECK(result.full_checks <= 100 + built.graph.unreachable());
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

TEST_CASE("zero and minus zero are the same vector") {
  Data data{2, Metric::kL2, {0.0F, 1.0F, -0.0F, 1.0F, 2.0F, 3.0F}, {}};
  CHECK(build(data, small_params()).graph.nodes() == 2);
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

TEST_CASE("rows that the walk cannot reach are always found") {
  GraphParams weak;
  weak.links = 2;
  weak.build_effort = 3;
  for (const Metric metric : kMetrics) {
    const Built built = build(make_data(shapes::clustered, 1000, 0, 8, metric, seed_or(38)), weak);
    CAPTURE(name_of(metric));
    REQUIRE(built.graph.unreachable() > 0);
    uint32_t missing = 0;
    for (uint32_t slot = 0; slot < 1000; ++slot) {
      Bitmap allowed(1000);
      allowed.set(slot);
      SearchOptions options;
      options.allowed = &allowed;
      const std::vector<float> query(built.data.set().at(slot), built.data.set().at(slot) + 8);
      const SearchResult result = built.search(query, 10, options);
      if (result.hits.size() != 1 || result.hits[0].slot != slot) ++missing;
    }
    CHECK(missing == 0);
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
    CHECK(complete.visited >= 3000 - built.graph.unreachable());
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

TEST_CASE("the unreachable rows count as work") {
  GraphParams weak;
  weak.links = 2;
  weak.build_effort = 3;
  const Built built = build(make_data(shapes::clustered, 1000, 1, 8, Metric::kL2, seed_or(38)), weak);
  const uint64_t listed = built.graph.unreachable();
  REQUIRE(listed > 100);
  CHECK(built.search(built.data.queries[0], 10, {}, listed - 1).gave_up);
  const SearchResult result = built.search(built.data.queries[0], 10, {}, listed + 300);
  CHECK((result.gave_up || result.visited <= 300));
  CHECK_FALSE(built.search(built.data.queries[0], 10, {}, listed + 1000).gave_up);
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
      const Graph back = must(Graph::read(stored(built.graph), count));
      CHECK(back.nodes() == count);
    }
  }
}

TEST_CASE("one thread and one seed give one graph") {
  const auto bytes = [](uint64_t seed) {
    GraphParams params = small_params();
    params.seed = seed;
    return stored(build(make_data(shapes::random, 600, 0, 6, Metric::kDot, seed_or(44)), params).graph);
  };
  CHECK(bytes(1) == bytes(1));
  CHECK(bytes(1) != bytes(2));
}

TEST_CASE("cancel stops a build") {
  const Data data = make_data(shapes::random, 20000, 0, 8, Metric::kCosine, seed_or(45));
  for (const unsigned workers : {0U, 3U}) {
    ThreadPool pool(workers);
    const CodeSet codes = CodeSet::build(data.set(), pool);
    std::atomic<bool> cancel{true};
    const Status early = Graph::build(data.set(), codes, {}, pool, &cancel).status();
    check_refused(early, Code::kResourceExhausted, "cancelled");
    cancel = false;
    std::thread later([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      cancel = true;
    });
    check_refused(Graph::build(data.set(), codes, {}, pool, &cancel).status(), Code::kResourceExhausted, "cancelled");
    later.join();
  }
}

TEST_CASE("a graph built by several threads is as good, and many threads can search it") {
  for (const Metric metric : {Metric::kDot, Metric::kL2}) {
    const Built built = build(make_data(shapes::random, 3000, 20, 12, metric, seed_or(46)), small_params(), 3);
    CHECK(built.graph.trusted());
    CHECK(built.recall(100) >= 0.95);
    std::vector<SearchResult> expected;
    for (const std::vector<float>& query : built.data.queries) expected.push_back(built.search(query, 50));
    std::atomic<int> wrong{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 8; ++t) {
      readers.emplace_back([&, t] {
        for (size_t i = 0; i < 200; ++i) {
          const size_t q = (i + static_cast<size_t>(t)) % expected.size();
          const Result<SearchResult> result = index::search_graph(built.graph, built.data.set(), built.codes,
                                                                  built.data.queries[q], 50, kNoLimit, {});
          if (!result.ok() || !same_hits(result->hits, expected[q].hits)) ++wrong;
        }
      });
    }
    for (std::thread& reader : readers) reader.join();
    CHECK(wrong == 0);
  }
}

// With 2 links per level the levels are high, so a new highest node often replaces the entry while
// other threads read it. Without the lock on the entry, the race detector reports this test.
TEST_CASE("several threads can replace the entry of a graph during the build") {
  const Data data = make_data(shapes::random, 1500, 1, 4, Metric::kL2, seed_or(49));
  ThreadPool pool(3);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  for (uint64_t seed = 0; seed < 30; ++seed) {
    GraphParams params;
    params.links = 2;
    params.build_effort = 4;
    params.check_queries = 2;
    params.seed = seed;
    const Graph graph = must(Graph::build(data.set(), codes, params, pool));
    SearchOptions options;
    options.k = 1500;
    const auto all = index::search_graph(graph, data.set(), codes, data.queries[0], 1500, kNoLimit, options);
    CHECK(must(all).hits.size() == 1500);  // every row is reachable or listed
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
  for (const uint32_t links : {0U, 1U, 129U}) {
    GraphParams params;
    params.links = links;
    check_refused(Graph::build(built.data.set(), built.codes, params, pool).status(), Code::kInvalidArgument, "links");
  }
}

// A changed file can hold any bits in its vectors and codes. The answers are then worthless, but
// each call must end and must stay inside its arrays. The memory checker watches.
TEST_CASE("damaged numbers in vectors and codes never break a build or a search") {
  Numbers numbers(seed_or(48));
  ThreadPool pool(0);
  const float bad[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                       -std::numeric_limits<float>::infinity(), 3e38F, -3e38F, 1e-45F};
  for (const Metric metric : kMetrics) {
    for (int round = 0; round < 6; ++round) {
      Data data = make_data(shapes::random, 300, 2, 6, metric, numbers.below(1000));
      const CodeSet good_codes = CodeSet::build(data.set(), pool);
      const Graph good_graph = must(Graph::build(data.set(), good_codes, small_params(), pool));
      for (int i = 0; i < 40 * (1 + round % 3); ++i) data.rows[numbers.below(1800)] = bad[numbers.below(6)];
      CodeSet bad_codes = good_codes;
      for (int i = 0; i < 40; ++i) {
        bad_codes.scales[numbers.below(300)] = static_cast<float>(numbers.below(2)) * 4e18F;
        bad_codes.lengths[numbers.below(300)] = static_cast<float>(numbers.below(2)) * 4e18F;
        bad_codes.codes[numbers.below(1800)] = -128;
      }
      for (const CodeSet* codes : {&good_codes, static_cast<const CodeSet*>(&bad_codes)}) {
        const std::vector<float>& query = data.queries[0];
        const SearchResult walked =
            must(index::search_graph(good_graph, data.set(), *codes, query, 20, kNoLimit, {}));
        const SearchResult scanned = must(index::scan(data.set(), codes, query, {}));
        CHECK(walked.hits.size() <= 10);
        CHECK(walked.visited <= 301);
        CHECK(scanned.hits.size() <= 10);
        CHECK(Graph::build(data.set(), *codes, small_params(), pool).ok());
      }
      CHECK(must(index::scan(data.set(), nullptr, data.queries[0], {})).hits.size() == 10);
      const CodeSet rebuilt = CodeSet::build(data.set(), pool);
      CHECK(must(index::scan(data.set(), &rebuilt, data.queries[0], {})).hits.size() <= 10);
    }
  }
}

TEST_CASE("the marks of a walk stay correct after 65,536 walks") {
  index::VisitedMarks marks;
  int wrong = 0;
  for (uint32_t round = 0; round < 70000; ++round) {
    marks.restart(4);
    if (!marks.first_visit(round % 2) || marks.first_visit(round % 2)) ++wrong;
  }
  marks.restart(4);
  for (uint32_t node = 0; node < 4; ++node) CHECK(marks.first_visit(node));
  CHECK(wrong == 0);
}
