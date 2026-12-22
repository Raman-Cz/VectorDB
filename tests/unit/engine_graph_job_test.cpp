// Graphs are built in a step of their own, after the segment is published.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>

#include "engine_test_bench.h"
#include "engine_test_history.h"
#include "engine_test_secret.h"
#include "engine_test_threaded.h"
#include "store/container.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint32_t kRows = 60;

Options with_graphs(Options options = manual_options()) {
  options.graph_min_rows = 50;
  return options;
}

std::vector<Row> many_rows(uint32_t count, const std::string& prefix = "r") {
  std::vector<Row> rows;
  for (uint32_t i = 0; i < count; ++i) {
    const float x = static_cast<float>(i);
    rows.push_back({prefix + std::to_string(i), {{"v", {std::sin(x), std::cos(x)}}}, {}, {{"n", value(static_cast<int>(i))}}});
  }
  return rows;
}

void put_large(DocsMachine& m, const std::string& prefix = "r", uint32_t count = kRows) {
  must(m.db->put("docs", many_rows(count, prefix)));
  must(m.db->flush());
}

bool job_once(Machine& m) {
  if (!possible(*m.db, Step::kMergeBuild)) return false;
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  return true;
}

uint64_t graphs(const Machine& m) { return m.db->stats().collections.at("docs").graphs; }

// The same graph in a new file that says "this graph finds none of the best rows".
void write_untrusted(Fs& fs, uint64_t from, uint64_t to) {
  const store::Id16 database = must(store::read_manifest(fs, "db")).database_id;
  Bytes graph;
  {
    const std::string path = join_path("db", store::file_name(store::FileKind::kGraph, from));
    const auto file = must(store::ContainerReader::open(must(fs.open_read(path)), {store::FileKind::kGraph, database, from}));
    graph = must(file.read("graph"));
  }
  constexpr size_t kRecallAt = (1 + 8 + 4) + (1 + 1 + 4 + 4 + 4);  // the header of the engine, then that of the graph
  std::fill_n(graph.begin() + kRecallAt, sizeof(float), uint8_t{0});
  if (from == to) REQUIRE_OK(fs.remove(join_path("db", store::file_name(store::FileKind::kGraph, from))));
  must(write_graph_file(fs, "db", database, to, graph));
  REQUIRE_OK(fs.sync_folder("db"));
}

}  // namespace

TEST_CASE("a large segment gets its graph in a step of its own, and a small one gets none") {
  DocsMachine m(1, with_graphs());
  put_large(m, "small", 49);
  CHECK_FALSE(job_once(m));
  std::vector<Row> rows = many_rows(49, "large");
  rows.push_back(numbered_row("one more", 1));
  rows.push_back({"without a vector", {}, {}, {}});
  must(m.db->put("docs", rows));
  must(m.db->flush());
  CHECK(graphs(m) == 0);
  const std::string before = contents(*m.db);
  CHECK(job_once(m));
  CHECK_FALSE(job_once(m));
  CHECK(graphs(m) == 1);
  CHECK(m.db->stats().collections.at("docs").untrusted_graphs == 0);
  CHECK(m.files_like(".graph").size() == 1);
  CHECK(contents(*m.db) == before);
  m.power_cut();
  REQUIRE_OK(m.open());
  CHECK(graphs(m) == 1);
  CHECK(m.db->stats().recovery.damaged_graphs == 0);
  CHECK(contents(*m.db) == before);
  CHECK_FALSE(job_once(m));
  History::check_files(m);
}

TEST_CASE("rows without a vector do not count for a graph") {
  DocsMachine m(1, with_graphs());
  std::vector<Row> rows = many_rows(49);
  for (int i = 0; i < 20; ++i) rows.push_back({"without" + std::to_string(i), {}, {}, {}});
  must(m.db->put("docs", rows));
  must(m.db->flush());
  CHECK_FALSE(job_once(m));
}

TEST_CASE("a damaged, missing or untrusted graph is reported and built again") {
  DocsMachine m(1, with_graphs());
  put_large(m);
  CHECK(job_once(m));
  const std::string before = contents(*m.db);
  const std::string name = m.files_like(".graph").at(0);
  REQUIRE_OK(m.db->close());
  uint64_t damaged = 1;
  SUBCASE("damaged") { REQUIRE(m.fs.flip_bit("db/" + name, 5000 * 8)); }
  SUBCASE("missing") { REQUIRE_OK(m.fs.remove("db/" + name)); }
  SUBCASE("untrusted") {
    const uint64_t number = store::parse_name(name).number;
    write_untrusted(m.fs, number, number);
    damaged = 0;
  }
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().recovery.damaged_graphs == damaged);
  CHECK(m.db->stats().collections.at("docs").untrusted_graphs == 1 - damaged);
  CHECK(contents(*m.db) == before);
  CHECK(job_once(m));
  CHECK(graphs(m) == 1);
  CHECK(m.db->stats().collections.at("docs").untrusted_graphs == 0);
  CHECK(m.files_like(".graph").size() == 1);
  CHECK(m.files_like(".graph").at(0) != name);
  CHECK_FALSE(job_once(m));
  History::check_files(m);
}

TEST_CASE("a merge removes the graphs of its sources, and the new segment gets its own") {
  DocsMachine m(1, with_graphs());
  put_large(m);
  CHECK(job_once(m));
  for (int i = 0; i < 15; ++i) m.remove("r" + std::to_string(i));
  CHECK(job_once(m));  // the rewrite
  CHECK(m.files_like(".graph").empty());
  CHECK(graphs(m) == 0);
  CHECK_FALSE(job_once(m));  // 45 rows are too few
  put_large(m, "x");
  must(m.db->remove("docs", {"x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11"}));
  CHECK(job_once(m));  // a rewrite comes before a graph, because it would throw the graph away
  CHECK(graphs(m) == 0);
}

TEST_CASE("marks that arrive during the build of a graph count, also at the next open") {
  DocsMachine m(1, with_graphs());
  put_large(m);
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  m.remove("r1");
  must(m.db->flush());  // the manifest has the mark and no graph
  m.remove("r2");
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  m.remove("r3");
  const auto check = [&] {
    CHECK(graphs(m) == 1);
    CHECK(m.db->stats().collections.at("docs").rows == kRows - 3);
    CHECK(m.db->stats().collections.at("docs").deleted_rows == 3);
    SearchRequest search;
    search.vector = std::vector<float>{std::sin(1.0F), std::cos(1.0F)};
    search.k = 3;
    for (const SearchHit& hit : must(m.db->search("docs", search)).hits) CHECK(hit.row.id != "r1");
  };
  check();
  m.power_cut();
  REQUIRE_OK(m.open());
  check();
}

TEST_CASE("the graph of a segment that is gone, or of a dropped field, is discarded") {
  DocsMachine m(1, with_graphs());
  SchemaChange change;  // the default field cannot be dropped, so the graph is in another one
  change.add_vector = VectorFieldSpec{"w", 2, Metric::kL2, ""};
  must(m.db->change_schema("docs", change));
  std::vector<Row> rows = many_rows(kRows);
  for (Row& row : rows) {
    row.vectors["w"] = row.vectors["v"];
    row.vectors.erase("v");
  }
  must(m.db->put("docs", rows));
  must(m.db->flush());
  SchemaChange drop;
  drop.drop_vector = "w";
  SUBCASE("the collection is dropped and flushed") {
    REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
    must(m.db->drop_collection("docs"));
    must(m.db->flush());
    CHECK(m.files_like(".graph").size() == 1);
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    CHECK(m.files_like(".graph").empty());
  }
  SUBCASE("the field is dropped") {
    REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
    must(m.db->change_schema("docs", drop));
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    CHECK(m.files_like(".graph").empty());
    CHECK(graphs(m) == 0);
  }
  SUBCASE("the field is dropped after the publish") {
    CHECK(job_once(m));
    must(m.db->change_schema("docs", drop));
    must(m.db->flush());
    REQUIRE_OK(m.open());
    CHECK(m.db->stats().recovery.damaged_graphs == 0);  // nobody needs it, and it is not damaged
    CHECK(m.files_like(".graph").empty());
  }
  REQUIRE_OK(m.open());
  History::check_files(m);
}

TEST_CASE("the graph of a segment that a merge has replaced is discarded") {
  Bench bench(with_graphs());
  must(bench.commit(bench.put(many_rows(kRows))));
  bench.flush();
  GraphResult graph = bench.build_next_graph();
  const std::string name = store::file_name(store::FileKind::kGraph, graph.number);
  std::vector<std::string> ids;
  for (int i = 0; i < 15; ++i) ids.push_back("r" + std::to_string(i));
  must(bench.commit(bench.remove(ids)));
  REQUIRE_OK(bench.committer().publish_job(bench.build_next_job()));  // the queue never does this
  REQUIRE_OK(bench.committer().publish_job(std::move(graph)));
  const auto names = must(bench.fs.list("db"));
  CHECK(std::ranges::find(names, name) == names.end());
  CHECK(bench.view()->segments.at("docs").graphs == 0);
  CHECK(bench.view()->snapshot.collections.at("docs")->totals.rows == kRows - 15);
}

TEST_CASE("a graph that fails its check again is not built a third time in the same run") {
  Bench bench(with_graphs());
  must(bench.commit(bench.put(many_rows(kRows))));
  bench.flush();
  GraphResult graph = bench.build_next_graph();
  // The build takes the same time and gives the same poor graph each time.
  const uint64_t number = bench.shared.take_file_number();
  write_untrusted(bench.fs, graph.number, number);
  graph.segment.file = must(graph.work.segment.file->with_graph(bench.fs, "db", graph.work.field, number));
  graph.segment.entry.graphs[graph.work.field] = graph.number = number;
  REQUIRE_OK(bench.committer().publish_job(std::move(graph)));
  CHECK(bench.view()->segments.at("docs").untrusted_graphs == 1);
  CHECK_FALSE(bench.committer().next_job().has_value());
}

TEST_CASE("only one of two graphs for the same segment is published") {
  Bench bench(with_graphs());
  must(bench.commit(bench.put(many_rows(kRows))));
  bench.flush();
  GraphResult first = bench.build_next_graph();
  GraphResult second = bench.build_next_graph();
  REQUIRE_OK(bench.committer().publish_job(std::move(first)));
  REQUIRE_OK(bench.committer().publish_job(std::move(second)));
  const store::Manifest manifest = must(store::read_manifest(bench.fs, "db"));
  CHECK(manifest.segments.at(0).graphs.size() == 1);
  int files = 0;
  for (const std::string& name : must(bench.fs.list("db"))) files += name.ends_with(".graph") ? 1 : 0;
  CHECK(files == 1);
}

TEST_CASE("a graph reserves memory before it starts, and its share goes back with its last snapshot") {
  Bench bench(with_graphs());
  must(bench.commit(bench.put(many_rows(kRows))));
  bench.flush();
  const uint64_t without = bench.shared.budget->used();
  const auto work = std::get<GraphBuild>(*bench.committer().next_job());
  {
    const uint64_t left = bench.shared.budget->limit() - without - bench.shared.options.memory_budget / 64;
    const Reservation others = must(bench.shared.budget->reserve(left - kRows * kGraphBuildBytes + 1));
    const uint64_t operations = bench.fs.operations();
    CHECK_CODE(build_graph(bench.shared, work, std::atomic<bool>(false)).status(), Code::kResourceExhausted);
    CHECK(bench.fs.operations() == operations);
  }
  REQUIRE_OK(bench.committer().publish_job(bench.build_next_graph()));
  const uint64_t memory = bench.view()->snapshot.collections.at("docs")->sources.at(0)->memory_bytes();
  CHECK(bench.shared.budget->used() == memory);
  CHECK(memory > without);
}

TEST_CASE("a full disk stops a graph, and it is built when there is space again") {
  constexpr uint64_t kWholeDisk = uint64_t{1} << 40;
  int failed = 0;
  int worked = 0;
  for (uint64_t extra = 0; extra < 60 * 1024; extra += 1024) {
    for (uint64_t seed = 1; seed <= 4; ++seed) {
      CAPTURE(extra);
      CAPTURE(seed);
      DocsMachine m(seed, with_graphs());
      put_large(m);
      uint64_t used = 0;
      for (const auto& [name, bytes] : m.disk()) used += bytes.size();
      m.fs.set_capacity(used + extra);
      Status status = m.db->run_step(Step::kMergeBuild);
      if (status.ok()) status = m.db->run_step(Step::kMergePublish);
      ++(status.ok() ? worked : failed);
      if (!status.ok()) CHECK_CODE(status, Code::kResourceExhausted);
      m.fs.set_capacity(kWholeDisk);
      REQUIRE_FALSE(m.db->stats().read_only);
      CHECK(job_once(m) == !status.ok());
      CHECK(graphs(m) == 1);
      must(m.db->put("docs", {numbered_row("last", 1)}));
      must(m.db->flush());  // it also deletes files that the full disk has kept
      History::check_files(m);
    }
  }
  CHECK(failed > 10);
  CHECK(worked > 10);
}

TEST_CASE("a stopped build of a graph writes nothing") {
  Bench bench(with_graphs());
  must(bench.commit(bench.put(many_rows(kRows))));
  bench.flush();
  const uint64_t operations = bench.fs.operations();
  auto job = bench.committer().next_job();
  CHECK_CODE(build_graph(bench.shared, std::get<GraphBuild>(*job), std::atomic<bool>(true)).status(), Code::kResourceExhausted);
  CHECK(bench.fs.operations() == operations);
}

TEST_CASE("with threads, graphs come by themselves, and a close does not wait for a build") {
  Options options = with_graphs(threaded(64 << 20));
  Threaded t(options);
  must(t.db->put("docs", many_rows(kRows)));
  must(t.db->flush());
  CHECK(becomes_true([&] { return t.db->stats().collections.at("docs").graphs == 1; }));
  for (int part = 0; part < 4; ++part) must(t.db->put("docs", many_rows(10'000, "p" + std::to_string(part) + "/")));
  must(t.db->flush());
  std::this_thread::sleep_for(std::chrono::milliseconds(30));  // the build has started, and it takes much longer
  REQUIRE_OK(t.db->close());
  int64_t files = 0;
  for (const std::string& line : t.fs.trace()) files += line.find("create ") != std::string::npos && line.find(".graph") != std::string::npos ? 1 : 0;
  CHECK(files == 1);
}
