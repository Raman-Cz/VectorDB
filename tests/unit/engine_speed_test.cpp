// Measures reads. Not part of a normal run: test_engine -tc="speed*" --no-skip
#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <random>

#include "engine_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint32_t kDim = 384;

template <class Work>
void measure(const std::string& name, int runs, const Work& work) {
  std::vector<double> times;
  for (int run = 0; run < runs; ++run) {
    const auto start = std::chrono::steady_clock::now();
    work(run);
    times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
  }
  std::sort(times.begin(), times.end());
  MESSAGE(name, ": median ", times[times.size() / 2], " ms, best ", times.front(), " ms, worst ", times.back(), " ms");
}

// Vectors in 1,000 groups, as real embeddings have groups. Texts of 20 words in which word i has a
// share of about 1 / i.
class Maker {
 public:
  Maker() : centres_(1000, std::vector<float>(kDim)) {
    for (auto& centre : centres_) std::ranges::generate(centre, [&] { return normal_(random_); });
  }
  std::vector<float> vector() {
    std::vector<float> v = centres_[random_() % centres_.size()];
    for (float& x : v) x += 0.7F * normal_(random_);
    return must(index::prepare_vector(v, kDim, Metric::kCosine));
  }
  std::string word() { return "w" + std::to_string(static_cast<int>(std::exp(uniform_(random_)))); }
  TestRow row(uint32_t i) {
    TestRow row{"row-" + std::to_string(i), {{1, vector()}}, {}, {}};
    for (int w = 0; w < 20; ++w) row.texts[2] += word() + " ";
    row.metadata = {{"tenant", value("t" + std::to_string(i % 100))}, {"year", value(int64_t{2000} + i % 20)}, {"lang", value(i % 3 == 0 ? "en" : "de")}};
    return row;
  }

 private:
  std::mt19937_64 random_{1};
  std::normal_distribution<float> normal_;
  std::uniform_real_distribution<double> uniform_{0, std::log(50'000.0)};
  std::vector<std::vector<float>> centres_;
};

store::Schema speed_schema() {
  store::Schema schema = test_schema();
  schema.vectors = {vector_field(1, "v", kDim, Metric::kCosine)};
  schema.texts = {{2, "body"}};
  schema.fields = {indexed_field(3, "tenant", filter::FieldType::kString), indexed_field(4, "year", filter::FieldType::kInt)};
  return schema;
}

Snapshot snapshot_of(const store::Schema& schema, const std::shared_ptr<const RowSource>& source) {
  auto view = std::make_shared<CollectionView>();
  view->schema = std::make_shared<store::Schema>(schema);
  view->totals = Totals::count(schema, {source.get()}, 1);
  view->sources = {source};
  Snapshot snapshot;
  snapshot.seq = 1;
  snapshot.collections["docs"] = view;
  return snapshot;
}

void measure_reads(const std::string& where, const Snapshot& snapshot, Maker& maker) {
  SimClock clock;
  const uint32_t rows = snapshot.collections.at("docs")->sources[0]->row_count();
  constexpr int kRuns = 100;
  std::vector<SearchRequest> requests(kRuns);
  for (SearchRequest& request : requests) request.vector = maker.vector();
  const auto run = [&](const std::string& name, const std::function<void(SearchRequest&)>& change) {
    std::vector<SearchRequest> changed = requests;
    for (SearchRequest& request : changed) change(request);
    uint32_t graphs = 0;
    uint64_t hits = 0;
    measure(where + ", " + name, kRuns, [&](int i) {
      const SearchResponse found = must(search_rows(snapshot, "docs", changed[static_cast<size_t>(i)], clock));
      graphs += found.method == Method::kGraph ? 1U : 0U;
      hits += found.hits.size();
    });
    MESSAGE("   by graph: ", graphs, " of ", kRuns, ", hits: ", hits);
  };
  const auto words = [&maker](SearchRequest& r) { r.text = maker.word() + " " + maker.word(); };
  const filter::Filter tenant{filter::Op::kEq, "tenant", {value("t7")}, {}};                   // 1%
  const filter::Filter years{filter::Op::kLt, "year", {value(2010)}, {}};                      // 50%
  const filter::Filter undeclared{filter::Op::kEq, "lang", {value("en")}, {}};                 // 33%
  run("vector", [](SearchRequest&) {});
  run("vector, exact", [](SearchRequest& r) { r.exact = true; });
  run("vector, 1% match", [&](SearchRequest& r) { r.filter = tenant; });
  run("vector, 50% match", [&](SearchRequest& r) { r.filter = years; });
  run("vector, undeclared field, 33% match", [&](SearchRequest& r) { r.filter = undeclared; });
  run("text of two words", [&](SearchRequest& r) { r.vector.reset(), words(r); });
  run("hybrid", words);
  measure(where + ", get of 1,000 ids with all parts", 20, [&](int i) {
    std::vector<std::string> ids;
    for (uint32_t j = 0; j < 1000; ++j) ids.push_back("row-" + std::to_string((j * 7919 + static_cast<uint32_t>(i)) % rows));
    REQUIRE(must(get_rows(snapshot, "docs", ids, {true, true, true})).rows.size() == 1000);
  });
}

}  // namespace

TEST_CASE("speed: a segment of 100,000 rows with 384 numbers, with and without a graph" * doctest::skip()) {
  const store::Schema schema = speed_schema();
  Maker maker;
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  ThreadPool pool(3);
  store::SegmentEntry entry;
  {
    Memtable table(kKey);
    set_metrics(table, schema);
    Pick pick{&table, {}};
    for (uint32_t i = 0; i < 100'000; ++i) pick.rows.push_back(table.add(prepared(maker.row(i)), 1));
    store::SegmentContent content;
    measure("build the content", 1, [&](int) { content = must(build_content(schema, {pick}, kKey, pool)); });
    entry = write_content(fs, 1, schema.collection, content);
  }
  std::shared_ptr<Segment> segment;
  measure("open the segment", 3, [&](int) { segment = must(Segment::open(fs, "db", kDatabase, entry, schema, kKey)); });
  MESSAGE("file: ", entry.bytes / 1'048'576, " MiB, memory: ", segment->memory_bytes() / 1'048'576, " MiB");
  measure_reads("segment", snapshot_of(schema, segment), maker);

  Bytes bytes;
  measure("build the graph with 4 threads", 1, [&](int) { bytes = must(segment->build_graph(1, pool, nullptr)); });
  must(write_graph_file(fs, "db", kDatabase, 2, bytes));
  std::shared_ptr<Segment> with_graph;
  measure("open the graph", 3, [&](int) { with_graph = must(segment->with_graph(fs, "db", 1, 2)); });
  MESSAGE("trusted: ", with_graph->graph_trusted(1), ", graph memory: ",
          (with_graph->memory_bytes() - segment->memory_bytes()) / 1'048'576, " MiB");
  const Snapshot snapshot = snapshot_of(schema, with_graph);
  measure_reads("segment with graph", snapshot, maker);

  SimClock clock;
  uint32_t same = 0;
  for (int i = 0; i < 100; ++i) {
    SearchRequest request;
    request.vector = maker.vector();
    const SearchResponse by_graph = must(search_rows(snapshot, "docs", request, clock));
    request.exact = true;
    for (const SearchHit& hit : must(search_rows(snapshot, "docs", request, clock)).hits) {
      same += std::ranges::any_of(by_graph.hits, [&](const SearchHit& h) { return h.row.id == hit.row.id; }) ? 1U : 0U;
    }
  }
  MESSAGE("recall@10 of the graph: ", same / 1000.0);
}

TEST_CASE("speed: a memtable of 64 MiB" * doctest::skip()) {
  const store::Schema schema = speed_schema();
  Maker maker;
  auto table = std::make_shared<Memtable>(kKey);
  set_metrics(*table, schema);
  std::vector<PreparedRow> rows;
  for (uint32_t i = 0; i < 40'000; ++i) rows.push_back(prepared(maker.row(i)));
  uint64_t shares = 0;
  measure("fill the memtable", 1, [&](int) {
    for (PreparedRow& row : rows) {
      if (table->memory_bytes() >= uint64_t{64} << 20) break;
      shares += Memtable::memory_needed(row);
      table->add(std::move(row), 1);
    }
  });
  MESSAGE(table->row_count(), " rows, ", table->memory_bytes() / 1'048'576, " MiB, shares ", shares / 1'048'576, " MiB");
  measure_reads("memtable", snapshot_of(schema, table), maker);
}
