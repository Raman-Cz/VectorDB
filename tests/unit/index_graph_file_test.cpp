#include <cstring>
#include <limits>

#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::CodeSet;
using index::Graph;
using index::GraphParams;
using index::SearchOptions;

namespace {

// The start of the stored form. Byte 0 is the version, byte 1 the metric.
constexpr size_t kDimAt = 2;
constexpr size_t kCountAt = 6;
constexpr size_t kChecksumAt = 10;
constexpr size_t kRecallAt = 14;
constexpr size_t kMinRecallAt = 18;
constexpr size_t kLostAt = 22;
constexpr size_t kNodesAt = 26;
constexpr size_t kLinksAt = 30;
constexpr size_t kEntryAt = 34;
constexpr size_t kLevelsAt = 38;

struct Stored {
  Data data;
  CodeSet codes;
  Bytes bytes;
  uint32_t nodes;
  size_t ground_at;
  size_t upper_at;
  size_t rows_at;
  size_t starts_at;

  uint32_t number(size_t at) const {
    uint32_t value = 0;
    std::memcpy(&value, bytes.data() + at, sizeof(value));
    return value;
  }
  Status with(size_t at, uint32_t value) const {
    Bytes changed = bytes;
    std::memcpy(changed.data() + at, &value, sizeof(value));
    return Graph::read(changed, codes).status();
  }
  // A file is either refused or safe to search. The memory checker watches the search.
  bool refused_or_safe(const Bytes& changed) const {
    const Result<Graph> graph = Graph::read(changed, codes);
    if (!graph.ok()) return true;
    bool good = true;
    Bitmap some(data.count());
    for (uint32_t i = 0; i < data.count(); i += 9) some.set(i);
    for (const Bitmap* allowed : {static_cast<const Bitmap*>(nullptr), static_cast<const Bitmap*>(&some)}) {
      SearchOptions options;
      options.allowed = allowed;
      const auto result = index::search_graph(graph.value(), data.set(), codes, data.queries[0], 20, 1000, options);
      good = good && result.ok() && result->hits.size() <= 10 && result->visited <= 1000;
    }
    return good;
  }
};

// 40 different vectors in 120 rows, with few links, so that the file has each kind of list.
Stored make_stored() {
  const auto shape = [](Numbers& numbers, uint32_t position, std::vector<double>& v) {
    Numbers one(position < 120 ? position % 40 : 1000 + numbers.below(1000));
    shapes::random(one, 0, v);
  };
  Stored s{make_data(shape, 120, 1, 6, Metric::kL2, 1), {}, {}, 40, 0, 0, 0, 0};
  ThreadPool pool(0);
  s.codes = CodeSet::build(s.data.set(), pool);
  GraphParams params;
  params.links = 2;
  params.build_effort = 2;
  const Graph graph = must(Graph::build(s.data.set(), s.codes, params, pool));
  REQUIRE(graph.nodes() == 40);
  REQUIRE(graph.extra_starts() >= 2);
  ByteWriter out;
  graph.write(out);
  s.bytes = out.take();
  size_t upper_blocks = 0;
  for (uint32_t node = 0; node < 40; ++node) upper_blocks += s.bytes[kLevelsAt + node];
  REQUIRE(upper_blocks > 0);
  s.ground_at = kLevelsAt + 40;
  s.upper_at = s.ground_at + size_t{40} * 5 * 4;
  s.rows_at = s.upper_at + upper_blocks * 3 * 4;
  s.starts_at = s.rows_at + (41 + 120) * 4 + 8;
  REQUIRE(s.starts_at + graph.extra_starts() * 4 == s.bytes.size());
  return s;
}

}  // namespace

TEST_CASE("a graph survives a round trip through bytes") {
  const Stored s = make_stored();
  const Graph back = must(Graph::read(s.bytes, s.codes));
  ByteWriter out;
  back.write(out);
  CHECK(out.take() == s.bytes);
  CHECK(back.nodes() == 40);

  ThreadPool pool(0);
  const Data data = make_data(shapes::random, 800, 10, 6, Metric::kCosine, seed_or(51));
  const CodeSet codes = CodeSet::build(data.set(), pool);
  const Graph graph = must(Graph::build(data.set(), codes, {}, pool));
  ByteWriter second;
  graph.write(second);
  const Graph read = must(Graph::read(second.span(), codes));
  CHECK(read.trusted() == graph.trusted());
  CHECK(read.checked_recall() == graph.checked_recall());
  CHECK(read.memory_bytes() == graph.memory_bytes());
  for (const std::vector<float>& query : data.queries) {
    CHECK(same_hits(must(index::search_graph(graph, data.set(), codes, query, 30, 10000, {})).hits,
                    must(index::search_graph(read, data.set(), codes, query, 30, 10000, {})).hits));
  }
}

TEST_CASE("a graph that was cut or extended is refused") {
  const Stored s = make_stored();
  for (size_t size = 0; size < s.bytes.size(); ++size) {
    // A copy of exactly this size, so that the memory checker sees every read behind the end.
    const Bytes cut(s.bytes.begin(), s.bytes.begin() + static_cast<long>(size));
    check_refused(Graph::read(cut, s.codes).status(), Code::kDamaged, size < s.ground_at ? "too short" : "wrong size");
  }
  Bytes longer = s.bytes;
  longer.push_back(0);
  check_refused(Graph::read(longer, s.codes).status(), Code::kDamaged, "wrong size");
}

TEST_CASE("a graph of other vectors is refused") {
  const Stored s = make_stored();
  ThreadPool pool(0);
  const auto read_with = [&](uint32_t count, uint32_t dim, Metric metric, uint64_t seed) {
    const Data other = make_data(shapes::random, count, 0, dim, metric, seed);
    return Graph::read(s.bytes, CodeSet::build(other.set(), pool)).status();
  };
  for (const uint32_t count : {119U, 121U}) {
    check_refused(read_with(count, 6, Metric::kL2, 1), Code::kDamaged, "does not match the segment");
  }
  check_refused(read_with(120, 5, Metric::kL2, 1), Code::kDamaged, "does not match the segment");
  check_refused(read_with(120, 6, Metric::kDot, 1), Code::kDamaged, "does not match the segment");
  // The same shape, but other numbers. Only the checksum of the codes can show this.
  check_refused(read_with(120, 6, Metric::kL2, 2), Code::kDamaged, "built with other codes");
  check_refused(s.with(kChecksumAt, s.number(kChecksumAt) ^ 1), Code::kDamaged, "built with other codes");
}

TEST_CASE("a graph with a neighbour that does not exist is refused") {
  const Stored s = make_stored();
  for (const uint32_t node : {0U, 39U}) {
    const size_t block = s.ground_at + size_t{node} * 5 * 4;
    REQUIRE(s.number(block) >= 1);
    check_refused(s.with(block + 4, 40), Code::kDamaged, "a list of neighbours");
    check_refused(s.with(block + 4, UINT32_MAX), Code::kDamaged, "a list of neighbours");
    check_refused(s.with(block, 5), Code::kDamaged, "a list of neighbours");  // more neighbours than places
    check_refused(s.with(block, UINT32_MAX), Code::kDamaged, "a list of neighbours");
  }
}

TEST_CASE("a graph whose upper level leads to a node without that level is refused") {
  const Stored s = make_stored();
  uint32_t low = 0;
  while (s.bytes[kLevelsAt + low] != 0) ++low;
  uint32_t checked = 0;
  for (size_t block = s.upper_at; block < s.rows_at; block += 3 * 4) {
    check_refused(s.with(block, 3), Code::kDamaged, "a list of neighbours");
    if (s.number(block) == 0) continue;
    ++checked;
    check_refused(s.with(block + 4, low), Code::kDamaged, "a list of neighbours");
    check_refused(s.with(block + 4, 40), Code::kDamaged, "a list of neighbours");
  }
  CHECK(checked > 0);
}

TEST_CASE("a graph with a wrong header, wrong rows or wrong extra starts is refused") {
  const Stored s = make_stored();
  const float nan = std::numeric_limits<float>::quiet_NaN();
  for (const float recall : {nan, -0.5F, 1.5F}) {
    check_refused(s.with(kRecallAt, std::bit_cast<uint32_t>(recall)), Code::kDamaged, "quality numbers");
    check_refused(s.with(kMinRecallAt, std::bit_cast<uint32_t>(recall)), Code::kDamaged, "quality numbers");
  }
  check_refused(s.with(kLostAt, 41), Code::kDamaged, "quality numbers");
  for (const uint32_t value : {121U, UINT32_MAX}) {
    check_refused(s.with(kNodesAt, value), Code::kDamaged, "wrong header");
  }
  CHECK_CODE(s.with(kNodesAt, 41), Code::kDamaged);  // possible, but then the arrays do not fit
  for (const uint32_t value : {0U, 1U, 129U, UINT32_MAX}) {
    check_refused(s.with(kLinksAt, value), Code::kDamaged, "wrong header");
  }
  check_refused(s.with(kLinksAt, 3), Code::kDamaged, "wrong size");
  for (const uint32_t value : {40U, UINT32_MAX}) check_refused(s.with(kEntryAt, value), Code::kDamaged, "wrong header");
  for (const size_t place : {kCountAt, kDimAt}) {
    check_refused(s.with(place, 40), Code::kDamaged, "does not match the segment");
  }
  for (const size_t place : {size_t{0}, size_t{1}}) {  // version, metric
    Bytes changed = s.bytes;
    changed[place] = 7;
    check_refused(Graph::read(changed, s.codes).status(), Code::kDamaged,
                  place == 0 ? "unknown version" : "does not match the segment");
  }

  check_refused(s.with(s.rows_at, 1), Code::kDamaged, "lists of rows");
  check_refused(s.with(s.rows_at + 4, 0), Code::kDamaged, "lists of rows");            // a node without rows
  check_refused(s.with(s.rows_at + size_t{40} * 4, 119), Code::kDamaged, "lists of rows");
  check_refused(s.with(s.rows_at + size_t{41} * 4, 120), Code::kDamaged, "lists of rows");
  const uint32_t second_row = s.number(s.rows_at + size_t{42} * 4);
  check_refused(s.with(s.rows_at + size_t{41} * 4, second_row), Code::kDamaged, "lists of rows");  // twice

  check_refused(s.with(s.starts_at, 40), Code::kDamaged, "extra starts");
  check_refused(s.with(s.starts_at + 4, s.number(s.starts_at)), Code::kDamaged, "extra starts");
  check_refused(s.with(s.starts_at - 8, 1), Code::kDamaged, "wrong size");
}

TEST_CASE("no changed byte makes a search leave its arrays") {
  const Stored s = make_stored();
  REQUIRE(s.refused_or_safe(s.bytes));
  uint32_t wrong = 0;
  uint32_t accepted = 0;
  for (size_t at = 0; at < s.bytes.size(); ++at) {
    for (const uint8_t change : {uint8_t{1}, uint8_t{0x80}, uint8_t{0xFF}}) {
      Bytes changed = s.bytes;
      changed[at] ^= change;
      if (!s.refused_or_safe(changed)) ++wrong;
      if (Graph::read(changed, s.codes).ok()) ++accepted;
    }
  }
  CHECK(wrong == 0);
  CHECK(accepted > 0);  // for example one neighbour changed into another that exists

  const uint64_t seed = seed_or(52);
  CAPTURE(seed);
  Numbers numbers(seed);
  for (int round = 0; round < 3000; ++round) {
    Bytes changed = s.bytes;
    // Numbers that are often valid: small values at places that hold a number.
    const auto places = static_cast<uint32_t>((s.bytes.size() - s.ground_at) / 4);
    for (int i = 0; i < 4; ++i) {
      const size_t at = s.ground_at + size_t{numbers.below(places)} * 4;
      const uint32_t value = numbers.below(45);
      std::memcpy(changed.data() + at, &value, sizeof(value));
    }
    if (!s.refused_or_safe(changed)) ++wrong;
  }
  CHECK(wrong == 0);
}
