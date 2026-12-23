// Database::check(): it finds a fault in every file, it names the file, and it never writes.
#include <algorithm>
#include <atomic>
#include <thread>

#include "base/plant.h"
#include "build_kind.h"
#include "engine_test_full.h"
#include "engine_test_history.h"
#include "engine_test_world.h"
#include "store/container.h"

namespace vw::test {
namespace {

bool names(const Status& status, const std::string& file) { return status.message().find(file) != std::string::npos; }

// The bytes of a log that no checksum covers: the zeros behind each group.
bool is_padding(Machine& m, const std::string& log, uint64_t at) {
  const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  const auto file = must(m.fs.open_read("db/" + log));
  bool covered = at < kBlockSize;
  const wal::Identity identity{manifest.database_id, manifest.secret};
  must(wal::scan_groups(*file, wal::log_number(log), identity, kBlockSize, must(file->size()), [&](const wal::FoundGroup& group) {
    covered = covered || (at >= group.at && at < group.at + group.bytes);
    return Status();
  }));
  return !covered;
}

}  // namespace

TEST_CASE("the check of a good database is ok and changes nothing") {
  FullMachine m;
  CHECK(m.files_like(".seg").size() == 2);
  CHECK(m.files_like(".graph").size() == 1);
  CHECK(m.files_like(".wal").size() >= 2);
  CHECK(m.db->stats().waiting_memtables > 0);
  const auto disk = m.disk();
  const std::string before = contents(*m.db);
  const uint64_t operations = m.fs.operations();
  REQUIRE_OK(m.db->check());
  CHECK(m.fs.operations() == operations);
  CHECK(m.disk() == disk);
  CHECK(contents(*m.db) == before);
  Machine empty;
  REQUIRE_OK(empty.open());
  REQUIRE_OK(empty.db->check());
  REQUIRE_OK(empty.db->close());
  CHECK_CODE(empty.db->check(), Code::kInvalidArgument);
}

TEST_CASE("the check works between all steps of the background work") {
  Options options = manual_options();
  options.flush_bytes = 1;  // each put fills a memtable
  Machine m(1, options);
  REQUIRE_OK(m.open());
  for (const Action& action : crossing_actions()) {
    CAPTURE(action.name);
    REQUIRE_OK(action.run(m));
    const uint64_t operations = m.fs.operations();
    REQUIRE_OK(m.db->check());
    REQUIRE(m.fs.operations() == operations);
  }
}

TEST_CASE("a check syncs nothing, and it works on a database that only reads") {
  Machine m;
  REQUIRE_OK(m.open());
  REQUIRE_OK(m.db->create_collection({"docs", {{"v", 2, index::Metric::kL2, ""}}, "", {}, {}}).status());
  const auto put = [&](const std::string& id, Durability level) {
    return m.db->put("docs", {{id, {{"v", {1, 2}}}, {}, {}}}, level);
  };
  REQUIRE_OK(put("a", Durability::kOs).status());
  REQUIRE(m.db->stats().durable_seq < m.db->stats().seq);
  const uint64_t operations = m.fs.operations();
  m.fs.fail_sync_at(operations + 1);
  REQUIRE_OK(m.db->check());
  CHECK(m.fs.operations() == operations);
  CHECK_FALSE(m.db->stats().read_only);
  CHECK(m.db->stats().durable_seq < m.db->stats().seq);
  m.fs.fail_write_at(operations + 1);  // a part of this group can be in the log now
  CHECK_CODE(put("b", Durability::kDisk).status(), Code::kOutcomeUnknown);
  REQUIRE(m.db->stats().read_only);
  REQUIRE_OK(m.db->check());
}

TEST_CASE("the check finds one flipped bit in every file and names the file") {
  FullMachine m(1500);
  const uint64_t seed = seed_or(1);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  uint32_t found = 0;
  for (const std::string& name : m.files()) {
    if (name == "LOCK") continue;
    CAPTURE(name);
    const uint64_t bits = m.fs.content("db/" + name)->size() * 8;
    for (int run = 0; run < (kFastBuild ? 60 : 6); ++run) {
      const uint64_t bit = random() % bits;
      CAPTURE(bit);
      if (name.ends_with(".wal") && is_padding(m, name, bit / 8)) continue;
      REQUIRE(m.fs.flip_bit("db/" + name, bit));
      const Status status = m.db->check();
      CHECK_CODE(status, Code::kDamaged);
      CHECK_MESSAGE(names(status, name), status.to_string());
      REQUIRE(m.fs.flip_bit("db/" + name, bit));
      ++found;
    }
  }
  CHECK(found > (kFastBuild ? 250u : 25u));
  REQUIRE_OK(m.db->check());
}

TEST_CASE("the check finds damage in the last group, where an open sees only a torn end") {
  DocsMachine m;
  m.put("a", 1);
  m.put("b", 2);
  const std::string name = m.files_like(".wal").at(0);
  const uint64_t last_group = m.fs.content("db/" + name)->size() - kBlockSize;
  REQUIRE_FALSE(is_padding(m, name, last_group + 70));
  REQUIRE(m.fs.flip_bit("db/" + name, (last_group + 70) * 8));
  const Status status = m.db->check();
  CHECK_CODE(status, Code::kDamaged);
  CHECK_MESSAGE(names(status, name), status.to_string());
}

TEST_CASE("the check reads the texts too, which an open leaves alone") {
  DocsMachine m;
  std::string text;
  while (text.size() < 300'000) text += "needle" + std::to_string(text.size()) + " ";
  must(m.db->put("docs", {{"long", {}, {{"body", text}}, {}}}));
  must(m.db->flush());
  const std::string name = m.files_like(".seg").at(0);
  const Bytes content = *m.fs.content("db/" + name);
  const std::string part = text.substr(150'000, 40);
  const auto middle = std::search(content.begin(), content.end(), part.begin(), part.end());
  REQUIRE(middle != content.end());
  REQUIRE(m.fs.flip_bit("db/" + name, static_cast<uint64_t>(middle - content.begin()) * 8));
  REQUIRE_OK(m.open());
  const Status status = m.db->check();
  CHECK_CODE(status, Code::kDamaged);
  CHECK_MESSAGE(names(status, name), status.to_string());
}

TEST_CASE("the check finds a file that is missing, cut, or not readable") {
  for (const std::string& name : FullMachine().files()) {
    if (name == "LOCK") continue;
    CAPTURE(name);
    FullMachine unreadable;
    unreadable.fs.set_unreadable("db/" + name, true);
    Status status = unreadable.db->check();
    CHECK_CODE(status, Code::kIoError);
    CHECK_MESSAGE(names(status, name), status.to_string());

    FullMachine missing;
    const Bytes content = *missing.fs.content("db/" + name);
    REQUIRE_OK(missing.fs.remove("db/" + name));
    status = missing.db->check();
    CHECK_CODE(status, Code::kDamaged);
    CHECK_MESSAGE(names(status, name), status.to_string());

    const uint64_t half = content.size() / 2 / kBlockSize * kBlockSize;
    for (const uint64_t size : {uint64_t{0}, half, uint64_t{content.size() - 1}}) {
      CAPTURE(size);
      FullMachine cut;
      REQUIRE_OK(cut.fs.remove("db/" + name));
      REQUIRE_OK(must(cut.fs.create("db/" + name))->write_at(0, ByteSpan(content).first(size)));
      status = cut.db->check();
      CHECK_CODE(status, Code::kDamaged);
      CHECK_MESSAGE(names(status, name), status.to_string());
    }
  }
}

TEST_CASE("the check finds a manifest that is valid, but not the one of this database") {
  FullMachine m;
  const store::Manifest good = must(store::read_manifest(m.fs, "db"));
  const auto check_with = [&](const std::function<void(store::Manifest&)>& change) {
    store::Manifest other = good;
    change(other);
    REQUIRE_OK(store::publish_manifest(m.fs, "db", other));
    return m.db->check();
  };
  CHECK_CODE(check_with([](store::Manifest& other) { --other.generation; }), Code::kDamaged);
  CHECK_CODE(check_with([](store::Manifest& other) { ++other.next_file_number; }), Code::kDamaged);
  CHECK_CODE(check_with([](store::Manifest& other) { other.secret[0] ^= 1; }), Code::kDamaged);
  REQUIRE_OK(check_with([](store::Manifest&) {}));
}

TEST_CASE("the check finds a graph that fits the segment by number, but belongs to other vectors") {
  FullMachine m(3000);
  REQUIRE_OK(m.db->check());
  const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  const auto entry = *std::ranges::find_if(manifest.segments, [](const auto& e) { return !e.graphs.empty(); });
  const auto [field, number] = *entry.graphs.begin();

  // The same segment with its vectors in another order.
  Memtable table(kKey);
  set_metrics(table, manifest.schemas.at(0));
  Pick pick{&table, {}};
  std::mt19937_64 random(1);
  for (uint32_t i = 0; i < entry.row_count; ++i) {
    const std::vector<float> vector = {static_cast<float>(random() % 3000), 1};
    pick.rows.push_back(table.add(prepared({"r" + std::to_string(i), {{field, vector}}, {}, {}}), 1));
  }
  ThreadPool pool(0);
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  const store::SegmentEntry other = write_content(fs, entry.number, entry.collection, must(build_content(manifest.schemas[0], {pick}, kKey, pool)));
  const auto segment = must(Segment::open(fs, "db", kDatabase, other, manifest.schemas[0], kKey));
  Bytes graph = must(segment->build_graph(field, pool, nullptr));

  // An open compares the checksum of the codes. So this graph gets the right one, from the old file.
  // It stands behind 13 bytes of the segment and 10 bytes of the graph (src/index/graph_file.cpp).
  const std::string name = store::file_name(store::FileKind::kGraph, number);
  const auto old_file = must(store::ContainerReader::open(must(m.fs.open_read("db/" + name)), {store::FileKind::kGraph, manifest.database_id, number}));
  const Bytes old_graph = must(old_file.read("graph"));
  REQUIRE_FALSE(std::equal(graph.begin() + 23, graph.begin() + 27, old_graph.begin() + 23));
  std::copy_n(old_graph.begin() + 23, 4, graph.begin() + 23);
  REQUIRE_OK(m.fs.remove("db/" + name));
  must(write_graph_file(m.fs, "db", manifest.database_id, number, graph));
  const Status status = m.db->check();
  CHECK_CODE(status, Code::kDamaged);
  CHECK_MESSAGE(names(status, name), status.to_string());
  CHECK_MESSAGE(names(status, "it does not fit the vectors"), status.to_string());
}

TEST_CASE("the check reads a graph too that no search uses, because its field was dropped") {
  FullMachine m;
  SchemaChange add;
  add.add_vector = VectorFieldSpec{"second", 3, Metric::kDot, ""};
  must(m.db->change_schema("docs", add));
  SchemaChange other_default;
  other_default.default_vector = "second";
  other_default.force = true;
  must(m.db->change_schema("docs", other_default));
  SchemaChange drop;
  drop.drop_vector = "v";
  must(m.db->change_schema("docs", drop));
  must(m.db->flush());
  REQUIRE_OK(m.db->check());
  const auto graphs = m.files_like(".graph");
  REQUIRE(graphs.size() == 1);
  REQUIRE(m.fs.flip_bit("db/" + graphs[0], 8 * (kBlockSize + 20)));
  const Status status = m.db->check();
  CHECK_CODE(status, Code::kDamaged);
  CHECK_MESSAGE(names(status, graphs[0]), status.to_string());
}

TEST_CASE("the check works while four threads write and flushes run" * doctest::timeout(120)) {
  Options options = manual_options();
  options.manual = false;
  options.flush_bytes = 20'000;
  DocsMachine m(3, options);
  std::atomic<bool> stop{false};
  std::vector<std::thread> writers;
  for (int writer = 0; writer < 4; ++writer) {
    writers.emplace_back([&, writer] {
      for (int n = 0; !stop; ++n) m.put("w" + std::to_string(writer) + "-" + std::to_string(n % 50), n, Durability::kOs);
    });
  }
  const uint64_t flushed = m.db->stats().flushed_seq;
  for (int i = 0; i < (kFastBuild ? 30 : 5); ++i) REQUIRE_OK(m.db->check());
  while (m.db->stats().flushed_seq == flushed) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  REQUIRE_OK(m.db->check());
  stop = true;
  for (std::thread& writer : writers) writer.join();
  REQUIRE_OK(m.db->check());
}

}  // namespace vw::test
