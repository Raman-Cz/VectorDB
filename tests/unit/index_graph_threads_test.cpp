#include <atomic>
#include <thread>

#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::CodeSet;
using index::Graph;
using index::GraphParams;
using index::SearchOptions;
using index::SearchResult;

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
    CHECK(must(all).hits.size() == 1500);  // the entry and the extra starts reach every row
  }
}

TEST_CASE("8 threads search one graph with different options while another graph is built") {
  const Data data = make_data(shapes::many_copies_of_one, 2000, 16, 10, Metric::kDot, seed_or(7006));
  ThreadPool pool(2);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  GraphParams params;
  params.links = 6;
  params.build_effort = 40;
  const Graph graph = must(Graph::build(data.set(), codes, params, pool));
  Bitmap some(2000);
  for (uint32_t i = 0; i < 2000; i += 7) some.set(i);
  const auto ask = [&](size_t i) {
    SearchOptions options;
    if (i % 2 == 0) options.allowed = &some;
    if (i % 5 == 0) options.should_stop = [] { return false; };
    const uint64_t limit = i % 3 == 0 ? 60 : kNoLimit;
    return must(index::search_graph(graph, data.set(), codes, data.queries[i % 16], 20 + 30 * (i % 4), limit, options));
  };
  std::vector<SearchResult> expected;
  for (size_t i = 0; i < 240; ++i) expected.push_back(ask(i));
  std::atomic<uint32_t> wrong{0};
  std::atomic<bool> done{false};
  std::vector<std::thread> readers;
  for (size_t t = 0; t < 8; ++t) {
    readers.emplace_back([&, t] {
      for (size_t i = t; i < 480 || !done; ++i) {
        const SearchResult result = ask(i % 240);
        const SearchResult& right = expected[i % 240];
        const bool same = same_hits(result.hits, right.hits) && result.visited == right.visited;
        if (!same || result.gave_up != right.gave_up) ++wrong;
      }
    });
  }
  for (uint64_t seed = 1; seed <= 3; ++seed) {
    params.seed = seed;
    const Graph other = must(Graph::build(data.set(), codes, params, pool));  // same vectors, codes and pool
    CHECK(other.nodes() == graph.nodes());
  }
  done = true;
  for (std::thread& reader : readers) reader.join();
  CHECK(wrong == 0);
}
