// What a build does with copies, parameters, `cancel` and damaged numbers, and what its own check measures.
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>

#include "base/plant.h"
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

TEST_CASE("zero and minus zero are the same vector") {
  Data data{2, Metric::kL2, {0.0F, 1.0F, -0.0F, 1.0F, 2.0F, 3.0F}, {}};
  CHECK(build(data, small_params()).graph.nodes() == 2);
}

// Pairs of different vectors with one 64-bit hash, found by solving the hash of src/index/copies.cpp.
TEST_CASE("different vectors with one hash do not share a node") {
  constexpr uint64_t kFactor = 0x9E3779B97F4A7C15U;
  const auto step = [](uint64_t h, uint32_t bits) { return std::rotl((h ^ bits) * kFactor, 29); };
  const auto usable = [](uint32_t bits) {
    const float x = std::bit_cast<float>(bits);
    return std::isfinite(x) && std::abs(x) < 1e17F && bits != 0x80000000U;
  };
  uint64_t inverse = kFactor;
  for (int i = 0; i < 6; ++i) inverse *= 2 - kFactor * inverse;
  Numbers numbers(seed_or(7008));
  Data data{2, Metric::kL2, {}, {}};
  for (uint64_t delta = 1; delta < 8; ++delta) {
    for (int i = 0; i < 100'000 && data.count() < 20; ++i) {
      const uint32_t a = numbers.below(UINT32_MAX);
      const uint64_t other = ((2 ^ a) + delta * inverse) & ((uint64_t{1} << 35) - 1);
      const uint32_t b = static_cast<uint32_t>(other) ^ 2U;
      const uint64_t h = step(2, a);
      const uint64_t g = step(2, b);
      const uint32_t c = numbers.below(UINT32_MAX);
      const uint32_t d = static_cast<uint32_t>(h ^ g) ^ c;
      if (!usable(a) || !usable(b) || !usable(c) || !usable(d) || step(h, c) != step(g, d)) continue;
      for (const uint32_t bits : {a, c, b, d}) data.rows.push_back(std::bit_cast<float>(bits));
    }
  }
  REQUIRE(data.count() >= 4);
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  CHECK(must(Graph::build(data.set(), codes, {}, pool)).nodes() == data.count());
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

TEST_CASE("a build refuses a parameter outside its range") {
  const Data data = make_data(shapes::random, 30, 0, 4, Metric::kL2, 1);
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  const auto status = [&](auto change) {
    GraphParams params;
    change(params);
    return Graph::build(data.set(), codes, params, pool).status();
  };
  for (const uint32_t links : {0U, 1U, 129U}) {
    check_refused(status([&](GraphParams& p) { p.links = links; }), Code::kInvalidArgument, "links");
  }
  check_refused(status([](GraphParams& p) { p.build_effort = 0; }), Code::kInvalidArgument, "build_effort");
  check_refused(status([](GraphParams& p) { p.check_queries = 0; }), Code::kInvalidArgument, "check_queries");
  for (const float recall : {-0.1F, 1.1F, std::numeric_limits<float>::quiet_NaN()}) {
    check_refused(status([&](GraphParams& p) { p.min_recall = recall; }), Code::kInvalidArgument, "min_recall");
  }
  for (const float recall : {0.0F, 1.0F}) {
    CHECK_CODE(status([&](GraphParams& p) { p.min_recall = recall; }), Code::kOk);
  }
}

// The test asks each row itself. If the build asks some row twice, uses another effort, or counts the
// row that it asks for, then the two numbers differ.
TEST_CASE("the checked recall is recall@10 at effort 100, without the asked row itself") {
  constexpr uint32_t kRows = 800;
  GraphParams poor;
  poor.links = 2;
  poor.build_effort = 3;
  poor.min_recall = 0;
  poor.check_queries = kRows;
  for (const Metric metric : kMetrics) {
    const Built built = build(make_data(shapes::random, kRows, 0, 24, metric, seed_or(61)), poor);
    double sum = 0;
    for (uint32_t row = 0; row < kRows; ++row) {
      const std::vector<float> query(built.data.set().at(row), built.data.set().at(row) + 24);
      Bitmap others(kRows, true);
      others.clear(row);
      SearchOptions options;
      options.allowed = &others;
      const float bar = plain_best(built.data.set(), query, options).back().score;
      for (const Hit& hit : built.search(query, 100, options).hits) sum += hit.score >= bar ? 0.1 : 0;
    }
    CAPTURE(name_of(metric));
    CHECK(built.graph.checked_recall() == doctest::Approx(sum / kRows).epsilon(1e-6));
    CHECK(built.graph.checked_recall() < 0.95F);  // a perfect graph could not show a wrong measurement
  }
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

// Another thread sets `cancel` when the build reaches a certain step. On a busy machine it can come
// too late to prove something, so the test tries again until it came in the first half of the step.
#if defined(VW_TEST_HOOKS)  // it counts with probes, and a release has none
TEST_CASE("cancel stops each step of a build") {
  struct Step {
    const char* probe;
    Shape shape;
    uint32_t rows;
  };
  GraphParams params = small_params();
  params.check_queries = 1000;
  for (const Step& step : {Step{"index.copies_merge_step", shapes::all_equal, 20000},
                           Step{"index.node_searched", shapes::random, 1000},
                           Step{"index.recall_question", shapes::random, 1000}}) {
    CAPTURE(step.probe);
    const Data data = make_data(step.shape, step.rows, 0, 64, Metric::kL2, seed_or(62));
    ThreadPool pool(1);
    const CodeSet codes = CodeSet::build(data.set(), pool);
    hooks::reset_probes();
    CHECK_CODE(Graph::build(data.set(), codes, params, pool).status(), Code::kOk);
    const uint64_t all = hooks::probe_count(step.probe);
    REQUIRE(all > 4);
    uint32_t proofs = 0;
    for (int i = 0; i < 200 && proofs == 0; ++i) {
      hooks::reset_probes();
      std::atomic<bool> cancel{false};
      std::atomic<bool> done{false};
      uint64_t before = all;
      std::thread other([&] {
        while (hooks::probe_count(step.probe) == 0 && !done) {}
        cancel = true;
        before = hooks::probe_count(step.probe);
      });
      const Status status = Graph::build(data.set(), codes, params, pool, &cancel).status();
      done = true;
      other.join();
      if (before > all / 2) continue;
      ++proofs;
      check_refused(status, Code::kResourceExhausted, "cancelled");
      CHECK(hooks::probe_count(step.probe) <= before + 4);  // two threads, and each can be inside one piece
    }
    CHECK(proofs == 1);
  }
}
#endif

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
