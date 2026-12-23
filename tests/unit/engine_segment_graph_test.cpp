// Graphs of a segment: when the search uses one, when it goes back to the scan, and which graph
// files are refused. DESIGN.md section 9, "Planner".
#include <algorithm>

#include "base/plant.h"
#include "engine/graph_plan.h"
#include "engine_test_random.h"
#include "store_test_files.h"

using namespace vw;
using namespace vw::test;

namespace {

#if defined(VW_TEST_HOOKS)
constexpr uint64_t kOnce = 1;
#else
constexpr uint64_t kOnce = 0;  // a release build counts no probes
#endif
constexpr uint32_t kDim = 8;
constexpr uint32_t kFar = 700;  // rows of the small group, far away from the others

store::Schema graph_schema() {
  store::Schema schema = test_schema();
  schema.vectors = {vector_field(1, "v1", kDim, Metric::kL2), vector_field(2, "v2", 2, Metric::kL2)};
  return schema;
}

// Rows with a vector in two groups, and some without. The small group is far away.
store::SegmentContent two_groups(const store::Schema& schema, uint32_t rows) {
  std::mt19937_64 random(7);
  std::normal_distribution<float> normal;
  ThreadPool pool(0);
  Memtable table(kKey);
  set_metrics(table, schema);
  Pick pick{&table, {}};
  const uint32_t every = rows / kFar;
  for (uint32_t i = 0; i < rows; ++i) {
    const bool far = i % every == 0 && i / every < kFar;
    std::vector<float> v(kDim);
    for (float& x : v) x = normal(random) + (far ? 60.0F : 0.0F);
    pick.rows.push_back(table.add(prepared({"r" + std::to_string(i), {{1, v}}, {}, {}}), 1));
    if (i % 50 == 0) pick.rows.push_back(table.add(prepared({"none" + std::to_string(i), {}, {}, {}}), 1));
  }
  return must(build_content(schema, {pick}, kKey, pool));
}

struct GraphWorld {
  store::Schema schema = graph_schema();
  SimFs fs{1};
  ThreadPool pool{0};
  std::shared_ptr<Segment> plain;
  Bytes graph;

  // The build of the graph takes most of the time, so all tests share its bytes.
  explicit GraphWorld(uint32_t rows = 4000) {
    static std::map<uint32_t, std::pair<store::SegmentContent, Bytes>> made;
    REQUIRE_OK(fs.create_folder("db"));
    const bool first = !made.contains(rows);
    if (first) made[rows].first = two_groups(schema, rows);
    const store::SegmentEntry entry = write_content(fs, 1, schema.collection, made[rows].first);
    plain = must(Segment::open(fs, "db", kDatabase, entry, schema, kKey));
    if (first) made[rows].second = must(plain->build_graph(1, pool, nullptr));
    graph = made[rows].second;
  }
  Result<std::shared_ptr<Segment>> with(const Bytes& bytes, uint64_t number) {
    must(write_graph_file(fs, "db", kDatabase, number, bytes));
    return plain->with_graph(fs, "db", 1, number);
  }
  Bitmap group(bool far) const {
    Bitmap rows = plain->with_vector(1, plain->row_count());
    rows.for_each([&](uint32_t row) {
      if ((plain->vector(1, row)[0] > 30) != far) rows.clear(row);
    });
    return rows;
  }
};

VectorQuery question(const std::vector<float>& vector, uint32_t k, uint32_t effort, bool exact = false) {
  VectorQuery query;
  query.field = 1;
  query.vector = vector;
  query.k = k;
  query.effort = effort;
  query.exact = exact;
  return query;
}

bool same_hits(const VectorAnswer& a, const VectorAnswer& b) {
  return std::ranges::equal(a.hits, b.hits, [](const VectorHit& x, const VectorHit& y) { return x.row == y.row && x.score == y.score; });
}

}  // namespace

TEST_CASE("the planner takes the graph only if it is cheaper, and stops it at the cost of the scan") {
  const auto uses = [](uint64_t rows, uint64_t matches, uint64_t effort) { return plan_graph(rows, matches, effort).use_graph; };
  // All rows match: 10 * effort against all rows.
  CHECK(uses(1001, 1001, 100));
  CHECK_FALSE(uses(1000, 1000, 100));
  // One row in ten matches: 10 * 100 * 10 = 10,000 against the matches only.
  CHECK(uses(100'010, 10'001, 100));
  CHECK_FALSE(uses(100'000, 10'000, 100));
  // More than one row in five: the scan reads all rows. Exactly one in five: only the matches.
  CHECK(plan_graph(100, 21, 10).work_limit == 100);
  CHECK(plan_graph(100, 20, 10).work_limit == 20);
  CHECK(plan_graph(100, 100, 10).work_limit == 100);
  CHECK_FALSE(uses(1'000'000, 1, 10));
  CHECK_FALSE(uses(1, 1, 4096));
  CHECK(uses(UINT32_MAX, UINT32_MAX, 4096));
}

TEST_CASE("a search uses a trusted graph, finds nearly all best rows, and `exact` still scans") {
  GraphWorld world;
  const auto segment = must(world.with(world.graph, 9));
  CHECK(segment->graph_trusted(1));
  CHECK_FALSE(segment->graph_trusted(2));
  CHECK_FALSE(world.plain->graph_trusted(1));
  CHECK(segment->graph_files() == std::map<uint32_t, uint64_t>{{1, 9}});
  CHECK(world.plain->graph_files().empty());
  CHECK(segment->memory_bytes() > world.plain->memory_bytes() + world.graph.size() / 2);

  const Bitmap all(segment->row_count(), true);
  uint32_t found = 0;
  for (uint32_t row = 0; row < 1000; row += 10) {
    const auto vector = segment->vector(1, row);
    if (vector.empty()) continue;
    const std::vector<float> query(vector.begin(), vector.end());
    const VectorAnswer by_graph = must(segment->search_vector(question(query, 10, 50), all));
    const VectorAnswer exact = must(segment->search_vector(question(query, 10, 50, true), all));
    REQUIRE(by_graph.used_graph);
    REQUIRE_FALSE(exact.used_graph);
    REQUIRE(same_hits(exact, must(world.plain->search_vector(question(query, 10, 50), all))));
    REQUIRE(by_graph.hits.size() == 10);
    for (const VectorHit& hit : by_graph.hits) {
      const auto same = std::ranges::find(exact.hits, hit.row, &VectorHit::row);
      if (same == exact.hits.end()) continue;
      REQUIRE(same->score == hit.score);
      ++found;
    }
  }
  CHECK(found >= 930);  // of 980
}

TEST_CASE("a graph that passes its work limit is replaced by a scan") {
  GraphWorld world;
  const auto segment = must(world.with(world.graph, 9));
  const std::vector<float> near_group(kDim, 0.0F);
  const Bitmap far = world.group(true);
  REQUIRE(far.count() == kFar);
  // The walk starts in the large group, where no row is allowed.
  hooks::reset_probes();
  VectorAnswer answer = must(segment->search_vector(question(near_group, 5, 10), far));
  CHECK(hooks::probe_count("engine.graph_gave_up") == kOnce);
  CHECK_FALSE(answer.used_graph);
  CHECK(answer.hits.size() == 5);
  CHECK(same_hits(answer, must(world.plain->search_vector(question(near_group, 5, 10), far))));
}

TEST_CASE("a graph that failed its check is never used") {
  GraphWorld world;
  Bytes bytes = world.graph;
  const size_t recall_at = (1 + 8 + 4) + (1 + 1 + 4 + 4 + 4);  // the header of the engine, then that of the graph
  float recall = 0;
  std::memcpy(&recall, bytes.data() + recall_at, sizeof(recall));
  REQUIRE(recall >= 0.95F);
  std::memset(bytes.data() + recall_at, 0, sizeof(recall));
  const auto segment = must(world.with(bytes, 9));
  CHECK_FALSE(segment->graph_trusted(1));
  CHECK(segment->graph_files().size() == 1);
  const std::vector<float> query(kDim, 1.0F);
  CHECK_FALSE(must(segment->search_vector(question(query, 10, 10), Bitmap(segment->row_count(), true))).used_graph);
}

TEST_CASE("the object with a graph shares the marks and the file with the object without it") {
  GraphWorld world;
  auto segment = must(world.with(world.graph, 9));
  world.plain->mark(3, 5);
  segment->mark(4, 6);
  for (const auto& same : {world.plain, segment}) {
    CHECK(same->marked_rows() == std::vector<uint32_t>{3, 4});
    CHECK_FALSE(same->visible(3, 5));
    CHECK(same->visible(4, 5));
  }
  const auto in_use = world.plain->in_use();
  world.plain.reset();
  CHECK_FALSE(in_use.expired());
  segment.reset();
  CHECK(in_use.expired());
}

TEST_CASE("a segment can have a graph for each vector field") {
  const store::Schema schema = graph_schema();
  std::mt19937_64 random(3);
  std::normal_distribution<float> normal;
  ThreadPool pool(0);
  Memtable table(kKey);
  set_metrics(table, schema);
  Pick pick{&table, {}};
  for (uint32_t i = 0; i < 300; ++i) {
    std::vector<float> first(kDim);
    for (float& x : first) x = normal(random);
    const std::vector<float> second = {normal(random), normal(random)};
    pick.rows.push_back(table.add(prepared({"r" + std::to_string(i), {{1, first}, {2, second}}, {}, {}}), 1));
  }
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  const store::SegmentEntry entry = write_content(fs, 1, schema.collection, must(build_content(schema, {pick}, kKey, pool)));
  std::shared_ptr<Segment> segment = must(Segment::open(fs, "db", kDatabase, entry, schema, kKey));
  for (const uint32_t field : {1U, 2U}) {
    must(write_graph_file(fs, "db", kDatabase, 10 + field, must(segment->build_graph(field, pool, nullptr))));
    segment = must(segment->with_graph(fs, "db", field, 10 + field));
  }
  CHECK(segment->graph_files() == std::map<uint32_t, uint64_t>{{1, 11}, {2, 12}});
}

TEST_CASE("`method` says what gave the hits, and an answer from a graph is not exact") {
  GraphWorld world;
  const auto with_graph = must(world.with(world.graph, 9));
  auto table = std::make_shared<Memtable>(kKey);
  set_metrics(*table, world.schema);
  auto view = std::make_shared<CollectionView>();
  view->schema = std::make_shared<store::Schema>(world.schema);
  view->totals = Totals::count(world.schema, {with_graph.get()}, 1);
  view->sources = {table, with_graph};
  Snapshot snapshot;
  snapshot.seq = 1;
  snapshot.collections["docs"] = view;
  SimClock clock;
  SearchRequest request;
  request.vector = std::vector<float>(kDim, 0.5F);
  request.effort = 20;
  SearchResponse found = must(search_rows(snapshot, "docs", request, clock));
  CHECK(found.method == Method::kGraph);  // the empty memtable compared nothing
  CHECK_FALSE(found.exact);
  CHECK_FALSE(found.stopped_early);
  CHECK(found.expected == 10);
  table->add(prepared({"x", {{1, std::vector<float>(kDim, 0.5F)}}, {}, {}}), 1);
  view->totals = Totals::count(world.schema, {table.get(), with_graph.get()}, 1);
  found = must(search_rows(snapshot, "docs", request, clock));
  CHECK(found.method == Method::kMixed);
  CHECK_FALSE(found.exact);
  CHECK(found.hits.at(0).row.id == "x");
  request.exact = true;
  found = must(search_rows(snapshot, "docs", request, clock));
  CHECK(found.method == Method::kScan);
  CHECK(found.exact);
}

TEST_CASE("a graph file for other vectors, of another kind or with other bytes is refused") {
  GraphWorld world(1500);
  const std::vector<std::pair<std::string, std::function<void(Bytes&)>>> faults = {
      {"another version", [](Bytes& b) { b[0] = 2; }},
      {"another segment", [](Bytes& b) { b[1] = 2; }},
      {"another field", [](Bytes& b) { b[9] = 2; }},
      {"too short", [](Bytes& b) { b.resize(b.size() - 1); }},
      {"too long", [](Bytes& b) { b.push_back(0); }},
      {"only a header", [](Bytes& b) { b.resize(13); }},
      {"nothing", [](Bytes& b) { b.clear(); }},
  };
  uint64_t number = 20;
  for (const auto& [name, change] : faults) {
    CAPTURE(name);
    Bytes bytes = world.graph;
    change(bytes);
    CHECK_CODE(world.with(bytes, ++number).status(), Code::kDamaged);
  }
  REQUIRE_OK(world.with(world.graph, 9).status());
  CHECK_CODE(world.plain->with_graph(world.fs, "db", 2, 9).status(), Code::kInvalidArgument);
  CHECK_FALSE(world.plain->with_graph(world.fs, "db", 1, 10).ok());  // no such file
  CHECK_CODE(world.plain->build_graph(2, world.pool, nullptr).status(), Code::kInvalidArgument);
  REQUIRE_OK(world.fs.rename("db/00000009.graph", "db/00000012.graph"));
  CHECK_CODE(world.plain->with_graph(world.fs, "db", 1, 12).status(), Code::kDamaged);
  const std::atomic<bool> cancel = true;
  const Status cancelled = world.plain->build_graph(1, world.pool, &cancel).status();
  CHECK_CODE(cancelled, Code::kResourceExhausted);
}

TEST_CASE("a changed graph with right checksums is refused, or gives only allowed rows with true scores") {
  const uint64_t seed = seed_or(1);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  GraphWorld world(1500);
  const Bitmap allowed = world.group(false);
  const std::vector<float> query(kDim, 0.25F);
  uint32_t used = 0;
  for (uint64_t number = 100; number < 180; ++number) {
    Bytes bytes = world.graph;
    for (uint64_t i = random() % 4; i < 4; ++i) bytes[random() % bytes.size()] = static_cast<uint8_t>(random() % 8);
    const auto segment = world.with(bytes, number);
    if (!segment.ok()) {
      CHECK_CODE(segment.status(), Code::kDamaged);
      continue;
    }
    const VectorAnswer answer = must(segment.value()->search_vector(question(query, 10, 10), allowed));
    used += answer.used_graph ? 1U : 0U;
    REQUIRE(answer.hits.size() == 10);
    for (const VectorHit& hit : answer.hits) {
      REQUIRE(allowed.test(hit.row));
      const auto vector = world.plain->vector(1, hit.row);
      REQUIRE(near(hit.score, plain_score(query, {vector.begin(), vector.end()}, Metric::kL2)));
    }
  }
  CHECK(used > 0);
}
