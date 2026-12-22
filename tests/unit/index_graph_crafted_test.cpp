// Graph files that no build would write: made by hand, number by number. A file can come from someone who
// writes correct checksums, so Graph::read must refuse each broken rule itself.
#include <algorithm>
#include <cstring>
#include <limits>
#include <set>

#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::CodeSet;
using index::Graph;
using index::Hit;
using index::SearchOptions;
using index::SearchResult;

namespace {

#if defined(NDEBUG)
constexpr uint32_t kTries = 10;  // the optimized build can try more
#else
constexpr uint32_t kTries = 1;
#endif
constexpr size_t kNodesAt = 26;  // where the number of nodes is stored

void put_numbers(ByteWriter& out, const std::vector<uint32_t>& numbers) {
  for (const uint32_t n : numbers) out.put(n);
}

// Every rule of the format can be broken on purpose.
struct HandMade {
  uint8_t metric;
  uint32_t dim;
  uint32_t count;
  uint32_t checksum;
  float recall = 1;
  float min_recall = 0.95F;
  uint32_t lost = 0;
  uint32_t nodes;
  uint32_t links = 2;
  uint32_t entry = 0;
  std::vector<uint8_t> levels;
  std::vector<uint32_t> ground;
  std::vector<uint32_t> upper;
  std::vector<uint32_t> row_at;
  std::vector<uint32_t> rows;
  std::vector<uint32_t> starts;

  // One node for each row, on level 0, without links and without starts.
  explicit HandMade(const CodeSet& codes)
      : metric(static_cast<uint8_t>(codes.metric)), dim(codes.dim), count(codes.count), checksum(codes.checksum()),
        nodes(codes.count), levels(codes.count), ground(size_t{codes.count} * 5) {}

  Bytes bytes() const {
    ByteWriter out;
    out.put(uint8_t{1});
    out.put(metric);
    for (const uint32_t n : {dim, count, checksum}) out.put(n);
    out.put(recall);
    out.put(min_recall);
    for (const uint32_t n : {lost, nodes, links, entry}) out.put(n);
    out.put_bytes(levels);
    for (const auto* list : {&ground, &upper, &row_at, &rows}) put_numbers(out, *list);
    out.put(static_cast<uint64_t>(starts.size()));
    put_numbers(out, starts);
    return out.take();
  }

  // Marks what level 0 reaches from the entry and the starts, by plain repetition.
  std::vector<bool> reached() const {
    std::vector<bool> met(nodes);
    met[entry] = true;
    for (const uint32_t node : starts) met[node] = true;
    for (bool changed = true; changed;) {
      changed = false;
      for (uint32_t node = 0; node < nodes; ++node) {
        const size_t block = size_t{node} * (1 + 2 * links);
        for (uint32_t i = 1; met[node] && i <= ground[block]; ++i) {
          if (met[ground[block + i]]) continue;
          met[ground[block + i]] = true;
          changed = true;
        }
      }
    }
    return met;
  }
  void add_needed_starts() {
    for (uint32_t node = 0; node < nodes; ++node) {
      if (!reached()[node]) starts.push_back(node);
    }
    std::sort(starts.begin(), starts.end());
  }
};

// Random links that keep every rule, but that no build would make.
HandMade random_graph(Numbers& numbers, const CodeSet& codes) {
  const uint32_t count = codes.count;
  HandMade g(codes);
  g.ground.clear();
  g.nodes = numbers.below(2) == 0 ? count : 1 + numbers.below(count);
  g.links = 2 + numbers.below(5);
  g.entry = numbers.below(g.nodes);
  const uint32_t top = numbers.below(5) == 0 ? 32 : numbers.below(4);
  g.levels.resize(g.nodes);
  for (uint8_t& level : g.levels) level = static_cast<uint8_t>(numbers.below(top + 1));
  g.levels[g.entry] = static_cast<uint8_t>(top);
  const auto list = [&](std::vector<uint32_t>& out, uint32_t level, uint32_t places) {
    std::vector<uint32_t> block(places + 1);
    const uint32_t wanted = numbers.below(places + 1);
    for (uint32_t i = 0; i < wanted; ++i) {
      const uint32_t node = numbers.below(g.nodes);
      if (g.levels[node] >= level) block[++block[0]] = node;  // also itself, also twice
    }
    out.insert(out.end(), block.begin(), block.end());
  };
  for (uint32_t node = 0; node < g.nodes; ++node) list(g.ground, 0, 2 * g.links);
  for (uint32_t node = 0; node < g.nodes; ++node) {
    for (uint32_t level = 1; level <= g.levels[node]; ++level) list(g.upper, level, g.links);
  }
  if (g.nodes < count) {
    std::vector<uint32_t> cuts;
    for (uint32_t i = 1; i < count; ++i) cuts.push_back(i);
    for (size_t i = cuts.size(); i > 1; --i) std::swap(cuts[i - 1], cuts[numbers.below(static_cast<uint32_t>(i))]);
    cuts.resize(g.nodes - 1);
    cuts.push_back(0);
    cuts.push_back(count);
    std::sort(cuts.begin(), cuts.end());
    g.row_at = cuts;
    for (uint32_t i = 0; i < count; ++i) g.rows.push_back(i);
    for (size_t i = count; i > 1; --i) std::swap(g.rows[i - 1], g.rows[numbers.below(static_cast<uint32_t>(i))]);
  }
  for (uint32_t node = 0; node < g.nodes; ++node) {
    if (numbers.below(4) == 0) g.starts.push_back(node);
  }
  g.add_needed_starts();
  return g;
}

// Searches with odd options. False if a result breaks a rule of index.h.
bool search_keeps_rules(Numbers& numbers, const Graph& graph, const Data& data, const CodeSet& codes) {
  SearchOptions options;
  const uint32_t limits_k[] = {1, 10, data.count(), UINT32_MAX};
  options.k = limits_k[numbers.below(4)];
  const uint32_t efforts[] = {0, 1, 10, UINT32_MAX};
  const uint64_t works[] = {0, 1, 50, kNoLimit};
  const uint64_t work = works[numbers.below(4)];
  Bitmap some(data.count());
  for (uint32_t i = 0; i < data.count(); ++i) {
    if (numbers.below(6) == 0) some.set(i);
  }
  if (numbers.below(2) == 0) options.allowed = &some;
  const Result<SearchResult> result =
      index::search_graph(graph, data.set(), codes, data.queries[0], efforts[numbers.below(4)], work, options);
  if (!result.ok() || result->visited > work || (result->gave_up && !result->hits.empty())) return false;
  std::set<uint32_t> seen;
  for (const Hit& hit : result->hits) {
    if (hit.slot >= data.count() || !seen.insert(hit.slot).second) return false;
    if (options.allowed != nullptr && !some.test(hit.slot)) return false;
  }
  return result->hits.size() <= options.k;
}

}  // namespace

TEST_CASE("graphs made by hand are searched safely, and one broken rule is refused") {
  const uint64_t seed = seed_or(7004);
  ThreadPool pool(0);
  uint32_t broken_rules = 0;
  uint32_t refused_good = 0;
  uint32_t accepted_bad = 0;
  uint32_t accepted_odd = 0;
  for (uint32_t round = 0; round < 1500 * kTries; ++round) {
    Numbers numbers(seed * 100'000 + round);
    const uint32_t count = 1 + numbers.below(60);
    const Metric metric = kMetrics[numbers.below(3)];
    const Data data = make_data(shapes::random, count, 1, 5, metric, round);
    const CodeSet codes = CodeSet::build(data.set(), pool);
    const HandMade good = random_graph(numbers, codes);
    const Result<Graph> graph = Graph::read(good.bytes(), codes);
    if (!graph.ok()) {
      ++refused_good;
      continue;
    }
    for (int i = 0; i < 4; ++i) broken_rules += search_keeps_rules(numbers, graph.value(), data, codes) ? 0U : 1U;

    // Break exactly one rule.
    HandMade bad = good;
    const uint32_t too_large[] = {good.nodes, good.nodes + 1, UINT32_MAX, 1U << 31};
    const uint32_t large = too_large[numbers.below(4)];
    const uint32_t node = numbers.below(good.nodes);
    const size_t block = size_t{node} * (1 + 2 * good.links);
    switch (numbers.below(12)) {
      case 0: bad.entry = large; break;
      case 1: bad.ground[block] = 1; bad.ground[block + 1] = large; break;
      case 2: bad.ground[block] = 2 * good.links + 1 + numbers.below(3); break;
      case 3: bad.levels[good.entry] = 33; break;
      case 4: bad.starts.push_back(large); break;
      case 5: bad.starts.insert(bad.starts.begin(), 2, node); break;
      case 6: bad.links = numbers.below(2) == 0 ? UINT32_MAX : 0; break;
      case 7: bad.nodes = count + 1; break;
      case 8: bad.checksum ^= 1U << numbers.below(32); break;
      case 9: numbers.below(2) == 0 ? ++bad.dim : bad.metric ^= 1; break;
      case 10: bad.lost = good.nodes + 1; break;
      default:
        if (bad.rows.empty()) {
          bad.recall = std::numeric_limits<float>::quiet_NaN();
        } else {
          bad.rows[numbers.below(count)] = count + numbers.below(3);
        }
    }
    if (Graph::read(bad.bytes(), codes).ok()) ++accepted_bad;

    // Any few numbers changed: refused, or safe.
    Bytes odd = good.bytes();
    for (uint32_t i = 0; i <= numbers.below(4); ++i) {
      const uint32_t values[] = {numbers.below(count + 2), 1U << numbers.below(32), UINT32_MAX - numbers.below(3), 0};
      const size_t at = kNodesAt + 4 * numbers.below(static_cast<uint32_t>((odd.size() - kNodesAt) / 4));
      const uint32_t value = values[numbers.below(4)];
      std::memcpy(odd.data() + at, &value, sizeof(value));
    }
    const Result<Graph> strange = Graph::read(odd, codes);
    if (!strange.ok()) continue;
    ++accepted_odd;
    broken_rules += search_keeps_rules(numbers, strange.value(), data, codes) ? 0U : 1U;
  }
  CHECK(refused_good == 0);
  CHECK(accepted_bad == 0);
  CHECK(accepted_odd > 50);
  CHECK(broken_rules == 0);
}

TEST_CASE("a graph file with starts that do not reach every node is refused") {
  const Data data = make_data(shapes::random, 100, 1, 4, Metric::kL2, 1);
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  HandMade g(codes);
  check_refused(Graph::read(g.bytes(), codes).status(), Code::kDamaged, "extra starts");  // no links, no starts
  for (uint32_t node = 1; node < 100; ++node) g.starts.push_back(node);
  CHECK_CODE(Graph::read(g.bytes(), codes).status(), Code::kOk);
  g.starts.pop_back();
  check_refused(Graph::read(g.bytes(), codes).status(), Code::kDamaged, "extra starts");
  g.ground[size_t{50} * 5] = 1;  // now node 50 leads to node 99
  g.ground[size_t{50} * 5 + 1] = 99;
  CHECK_CODE(Graph::read(g.bytes(), codes).status(), Code::kOk);
}

TEST_CASE("the extra starts are compared by code, count as work, and lead to every node") {
  const Data data = make_data(shapes::random, 100, 3, 4, Metric::kL2, 1);
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  HandMade g(codes);
  for (uint32_t node = 1; node < 100; ++node) g.starts.push_back(node);
  const Graph graph = must(Graph::read(g.bytes(), codes));
  CHECK(graph.extra_starts() == 99);
  for (const std::vector<float>& query : data.queries) {
    const auto search = [&](uint64_t limit) {
      return must(index::search_graph(graph, data.set(), codes, query, 20, limit, {}));
    };
    const SearchResult result = search(kNoLimit);
    CHECK(same_hits(result.hits, plain_best(data.set(), query, {})));
    CHECK(result.visited == 100);  // the entry and 99 starts
    CHECK(result.full_checks == 20);
    CHECK_FALSE(search(100).gave_up);
    CHECK(search(99).gave_up);
    CHECK(search(99).visited == 99);
  }
}

TEST_CASE("should_stop also ends the comparison of extra starts") {
  const Data data = make_data(shapes::random, 20000, 1, 8, Metric::kL2, 1);
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  HandMade g(codes);
  for (uint32_t node = 1; node < g.nodes; ++node) g.starts.push_back(node);
  const Graph graph = must(Graph::read(g.bytes(), codes));
  SearchOptions options;
  options.should_stop = [] { return true; };
  const SearchResult result =
      must(index::search_graph(graph, data.set(), codes, data.queries[0], 10, kNoLimit, options));
  CHECK(result.stopped);
  CHECK(result.visited < 2000);
  CHECK(result.full_checks <= 10);
  CHECK(result.hits.size() == 10);
}

TEST_CASE("a graph from a file is trusted only if recall, lost nodes and starts allow it") {
  const Data data = make_data(shapes::random, 100, 0, 4, Metric::kL2, 1);
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  // Every node leads to the next one, so the entry reaches all of them.
  HandMade ring(codes);
  for (uint32_t node = 0; node < 100; ++node) {
    ring.ground[size_t{node} * 5] = 1;
    ring.ground[size_t{node} * 5 + 1] = (node + 1) % 100;
  }
  const auto trusted = [&](auto change) {
    HandMade g = ring;
    change(g);
    return must(Graph::read(g.bytes(), codes)).trusted();
  };
  CHECK(trusted([](HandMade&) {}));
  CHECK(trusted([](HandMade& g) { g.recall = 0.95F; }));
  CHECK_FALSE(trusted([](HandMade& g) { g.recall = 0.94F; }));
  CHECK_FALSE(trusted([](HandMade& g) { g.lost = 1; }));
  CHECK(trusted([](HandMade& g) { g.starts = {1, 2, 3, 4, 5}; }));  // 1 in 20
  CHECK_FALSE(trusted([](HandMade& g) { g.starts = {1, 2, 3, 4, 5, 6}; }));
}

TEST_CASE("a graph file with levels above 32 or above the entry is refused") {
  const Data data = make_data(shapes::random, 10, 1, 4, Metric::kL2, 1);
  ThreadPool pool(0);
  const CodeSet codes = CodeSet::build(data.set(), pool);
  // The upper lists are there for each level, so only the rule about levels can refuse the file.
  const auto with_levels = [&](uint8_t of_entry, uint8_t of_other) {
    HandMade g(codes);
    for (uint32_t node = 1; node < 10; ++node) g.starts.push_back(node);
    g.levels[0] = of_entry;
    g.levels[7] = of_other;
    g.upper.assign(size_t{of_entry + 0U + of_other} * 3, 0);
    return Graph::read(g.bytes(), codes).status();
  };
  CHECK_CODE(with_levels(32, 0), Code::kOk);
  CHECK_CODE(with_levels(2, 2), Code::kOk);
  check_refused(with_levels(33, 0), Code::kDamaged, "a level is too high");
  check_refused(with_levels(2, 3), Code::kDamaged, "a level is too high");
}
