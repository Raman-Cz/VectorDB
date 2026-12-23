// What an open refuses, what it repairs, and what it reports.
#include <algorithm>
#include <map>
#include <random>

#include "engine_test_bench.h"

using namespace vw;
using namespace vw::test;

namespace {

// The files of the database, without LOCK: an open that refuses still takes the lock.
std::map<std::string, Bytes> data_files(Machine& m) {
  auto files = m.disk();
  files.erase("LOCK");
  return files;
}

void check_refused(Machine& m, Code code) {
  const auto before = data_files(m);
  CHECK_CODE(m.open(), code);
  CHECK(data_files(m) == before);
}

void delete_file(Machine& m, const std::string& name) {
  REQUIRE_OK(m.fs.remove("db/" + name));
  REQUIRE_OK(m.fs.sync_folder("db"));
}

void write_file(Machine& m, const std::string& name, const std::string& text) {
  auto file = must(m.fs.create("db/" + name));
  REQUIRE_OK(file->write_at(0, bytes_of(text)));
  REQUIRE_OK(file->sync(SyncKind::kFull));
  REQUIRE_OK(m.fs.sync_folder("db"));
}

// Rows in a segment, marks in the manifest, and requests in the log.
void fill(DocsMachine& m) {
  for (int i = 0; i < 6; ++i) m.put("r" + std::to_string(i), i);
  must(m.db->flush());
  m.remove("r1");
  m.put("r2", 20);
  m.put("new", 7);
}

}  // namespace

TEST_CASE("the report of an open says what was replayed") {
  DocsMachine m;
  fill(m);
  const std::string before = contents(*m.db);
  const uint64_t first_epoch = m.db->stats().epoch;
  m.power_cut();
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
  const Stats stats = m.db->stats();
  CHECK(stats.recovery.replayed_requests == 3);
  CHECK(stats.recovery.dropped_file.empty());
  CHECK(stats.recovery.removed_orphans == 0);
  CHECK(stats.epoch > first_epoch);
  REQUIRE_OK(m.db->close());
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().recovery.replayed_requests == 0);
  CHECK(m.db->stats().epoch > stats.epoch);
}

TEST_CASE("a torn end of the log is dropped and reported") {
  DocsMachine m;
  m.put("a", 1);
  const std::string log = m.files_like(".wal").at(0);
  const uint64_t end = m.fs.content("db/" + log)->size();
  m.put("b", 2);
  m.process_kill();
  REQUIRE(m.fs.flip_bit("db/" + log, end * 8 + 700));
  REQUIRE_OK(m.open());
  CHECK(m.number_of("a") == 1);
  CHECK(m.number_of("b") == -1);
  const RecoveryReport report = m.db->stats().recovery;
  CHECK(report.dropped_file == log);
  CHECK(report.dropped_at == end);
  CHECK(report.dropped_bytes > 0);
}

TEST_CASE("A2-10: damage in the last group is not a torn end if a manifest knows that it was safe") {
  Options options = manual_options();
  options.flush_bytes = 20'000;
  DocsMachine m(1, options);
  m.put("a", 1);
  must(m.db->put("docs", {{"large", {}, {{"body", std::string(30'000, 'x')}}, {}}}));  // it starts a flush
  REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
  m.put("a", 2);  // it marks the row a in the new segment, and it is the last group of the log
  REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
  m.process_kill();
  // Without a refusal, the mark would hide the old row and the new row would be lost.
  const std::vector<std::string> logs = m.files_like(".wal");
  REQUIRE(logs.size() == 1);
  REQUIRE(m.fs.flip_bit("db/" + logs[0], 4096 * 8 + 700));
  check_refused(m, Code::kDamaged);
}

TEST_CASE("A13: data files without a manifest are never a new database") {
  for (const std::string ending : {".wal", ".seg", ".graph"}) {
    Machine m;
    REQUIRE_OK(m.fs.create_folder("db"));
    write_file(m, "00000003" + ending, "something");
    check_refused(m, Code::kDamaged);
  }
  DocsMachine m;
  fill(m);
  REQUIRE_OK(m.db->close());
  delete_file(m, "MANIFEST");
  check_refused(m, Code::kDamaged);
}

TEST_CASE("a new folder whose name could not be made safe goes away again") {
  // Question 39: a second sync of the parent folder reports success, but the name is not safe.
  for (uint64_t seed = 1; seed <= 20; ++seed) {
    CAPTURE(seed);
    Machine m(seed);
    REQUIRE_OK(m.open());
    const std::vector<std::string> trace = m.fs.trace();
    const auto line = std::ranges::find_if(trace, [](const std::string& l) { return l.ends_with("sync folder ."); });
    REQUIRE(line != trace.end());
    Machine again(seed);
    again.fs.fail_sync_at(std::stoull(*line));
    CHECK_CODE(again.open(), Code::kIoError);
    CHECK_CODE(again.fs.list("db").status(), Code::kNotFound);
    REQUIRE_OK(again.open());
    must(again.db->create_collection(docs_spec()));
    again.power_cut();
    REQUIRE_OK(again.open());
    CHECK(again.db->stats().collections.size() == 1);
  }
}

TEST_CASE("the new folder also goes away if an open before has left its MANIFEST.tmp there") {
  Machine plain(1);
  REQUIRE_OK(plain.open());
  const std::vector<std::string> trace = plain.fs.trace();
  const auto line = std::ranges::find_if(trace, [](const std::string& l) { return l.ends_with("sync db/MANIFEST.tmp"); });
  REQUIRE(line != trace.end());
  Machine m(1);
  m.fs.fail_sync_at(std::stoull(*line));
  CHECK_CODE(m.open(), Code::kIoError);
  REQUIRE(m.disk().contains("MANIFEST.tmp"));
  const uint64_t before = m.fs.operations();
  m.fs.fail_sync_at(before + 2);  // after the lock: the sync of the parent folder
  CHECK_CODE(m.open(), Code::kIoError);
  CHECK(m.fs.trace().at(before + 1).ends_with("sync folder ."));
  CHECK_CODE(m.fs.list("db").status(), Code::kNotFound);
}

TEST_CASE("files with other names are neither data nor garbage") {
  Machine m;
  REQUIRE_OK(m.fs.create_folder("db"));
  const std::vector<std::string> names = {"notes.txt", "x.wal", "1.segment", "MANIFEST.tmp"};
  for (const std::string& name : names) write_file(m, name, "mine");
  REQUIRE_OK(m.open());
  must(m.db->create_collection(docs_spec()));
  must(m.db->flush());
  REQUIRE_OK(m.open());
  for (size_t i = 0; i < 3; ++i) CHECK(m.fs.content("db/" + names[i]) == bytes_of("mine"));
}

TEST_CASE("a missing file is damage") {
  for (const std::string ending : {".seg", ".wal"}) {
    DocsMachine m;
    fill(m);
    REQUIRE_OK(m.db->close());
    delete_file(m, m.files_like(ending).at(0));
    check_refused(m, Code::kDamaged);
  }
}

TEST_CASE("a file that cannot be read is an error, never a short file") {
  DocsMachine m;
  fill(m);
  const std::string before = contents(*m.db);
  REQUIRE_OK(m.db->close());
  for (const std::string& name : m.files()) {
    if (name == "LOCK") continue;
    CAPTURE(name);
    const auto disk = data_files(m);
    m.fs.set_unreadable("db/" + name, true);
    CHECK_CODE(m.open(), Code::kIoError);
    m.fs.set_unreadable("db/" + name, false);
    CHECK(data_files(m) == disk);
  }
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
}

TEST_CASE("a damaged bit anywhere gives the same rows or a refusal that changes nothing") {
  int refused = 0;
  int harmless = 0;
  std::mt19937_64 random(seed_or(1));
  for (const std::string kind : {"MANIFEST", ".seg", ".wal"}) {
    for (int i = 0; i < 150; ++i) {
      DocsMachine m;
      fill(m);
      const std::string before = contents(*m.db);
      REQUIRE_OK(m.db->close());
      const std::string name = m.files_like(kind).at(0);
      const uint64_t bit = random() % (m.fs.content("db/" + name)->size() * 8);
      CAPTURE(name);
      CAPTURE(bit);
      REQUIRE(m.fs.flip_bit("db/" + name, bit));
      const auto disk = data_files(m);
      const Status opened = m.open();
      if (opened.ok()) {
        ++harmless;
        CHECK(contents(*m.db) == before);
      } else {
        ++refused;
        CHECK_CODE(opened, Code::kDamaged);
        CHECK(data_files(m) == disk);
      }
    }
  }
  CHECK(refused > 200);
  CHECK(harmless > 0);  // for example the padding after a group
}

TEST_CASE("A7: orphans are deleted, and their numbers are never used again") {
  DocsMachine m;
  fill(m);
  REQUIRE_OK(m.db->close());
  write_file(m, "00000050.seg", "from a flush that did not finish");
  write_file(m, "00000040.graph", "from a graph build");
  const std::string before = [&] {
    REQUIRE_OK(m.open());
    return contents(*m.db);
  }();
  CHECK(m.db->stats().recovery.removed_orphans == 2);
  CHECK(m.files_like(".graph").empty());
  const std::vector<std::string> now = m.files();
  CHECK(std::ranges::find(now, "00000050.seg") == now.end());
  for (const std::string& name : m.files_like(".wal")) CHECK(wal::log_number(name) > 50);
  for (const std::string& name : m.files_like(".seg")) CHECK((store::parse_name(name).number < 40 || store::parse_name(name).number > 50));
  CHECK(must(store::read_manifest(m.fs, "db")).next_file_number > 50);
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
}

TEST_CASE("the requests of one group are replayed in their order") {
  Bench b;
  auto put = b.wait(b.put("a", 1));
  auto removed = b.wait(b.remove({"a"}));
  auto other = b.wait(b.put("b", 1));
  auto again = b.wait(b.put("b", 2));
  CHECK(b.commit_all() == 1);
  REQUIRE_OK(again.get().status());
  b.fs.power_cut();
  Shared shared(b.env, "db", manual_options());
  const Opened opened = must(open_folder(shared));
  const Snapshot& snapshot = opened.committer->view().get()->snapshot;
  const GetResult got = must(get_rows(snapshot, "docs", {"a", "b"}, kAll));
  CHECK(got.missing == std::vector<std::string>{"a"});
  CHECK(describe(got.rows.at(0)) == describe(numbered_row("b", 2)));
  CHECK(opened.report.replayed_requests == 5);
}

TEST_CASE("an open works with more data than the memory budget") {
  DocsMachine m;
  for (int i = 0; i < 20; ++i) must(m.db->put("docs", {{"r" + std::to_string(i), {}, {}, {{"large", value(std::string(10000, 'x').c_str())}}}}));
  const std::string before = contents(*m.db);
  m.power_cut();
  m.options.memory_budget = 100'000;
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
  CHECK(m.db->stats().memory_used > m.db->stats().memory_budget);
  CHECK_CODE(m.db->put("docs", {numbered_row("a", 1)}).status(), Code::kResourceExhausted);
  CHECK(m.remove("r1").deleted == 1);  // S4 of review C: only deletes can make it smaller
}

TEST_CASE("A2-9: one owner. The same folder gives the same database, and others are refused") {
  DocsMachine m;
  m.options.lock_note = "note of the test";
  REQUIRE_OK(m.open());
  const auto same = must(Database::open(m.env, "db", m.options));
  CHECK(same == m.db);
  CHECK(must(Database::open(m.env, "db//", m.options)) == m.db);
  const Status locked = m.fs.lock("db", "somebody else").status();
  CHECK_CODE(locked, Code::kLocked);
  REQUIRE_OK(m.db->close());
  REQUIRE_OK(m.db->close());  // the second one does nothing
  CHECK_CODE(m.db->put("docs", {}).status(), Code::kInvalidArgument);
  CHECK_CODE(m.db->flush().status(), Code::kInvalidArgument);
  CHECK(m.db->stats().read_only);
  // The old object still exists, but the folder is free.
  const auto next = must(Database::open(m.env, "db", m.options));
  CHECK(next != m.db);
  CHECK(next->stats().collections.size() == 1);
  // A failed open leaves the folder free too.
  REQUIRE_OK(next->close());
  m.fs.set_unreadable("db/MANIFEST", true);
  CHECK_CODE(Database::open(m.env, "db", m.options).status(), Code::kIoError);
  m.fs.set_unreadable("db/MANIFEST", false);
  REQUIRE_OK(Database::open(m.env, "db", m.options).status());
}

TEST_CASE("a graph that is damaged or missing is no reason to refuse") {
  for (const std::string fault : {"none", "damaged", "missing", "unreadable"}) {
    CAPTURE(fault);
    Machine m;
    REQUIRE_OK(m.open());
    CollectionSpec spec = docs_spec();
    spec.vectors[0].metric = Metric::kL2;
    must(m.db->create_collection(spec));
    std::vector<Row> rows;
    for (int i = 0; i < 400; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
    must(m.db->put("docs", rows));
    must(m.db->flush());
    const std::string before = contents(*m.db);
    REQUIRE_OK(m.db->close());
    // Merges build the graphs, and they are not here yet. So the test adds one by hand.
    store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
    store::SegmentEntry& entry = manifest.segments.at(0);
    const auto segment = must(Segment::open(m.fs, "db", manifest.database_id, entry, manifest.schemas.at(0), HashKey{}));
    const uint32_t field = manifest.schemas[0].vectors.at(0).id;
    ThreadPool pool(0);
    const Bytes graph = must(segment->build_graph(field, pool, nullptr));
    const uint64_t number = manifest.next_file_number++;
    must(write_graph_file(m.fs, "db", manifest.database_id, number, graph));
    entry.graphs[field] = number;
    ++manifest.generation;
    REQUIRE_OK(store::publish_manifest(m.fs, "db", manifest));
    const std::string path = "db/" + store::file_name(store::FileKind::kGraph, number);
    if (fault == "damaged") REQUIRE(m.fs.flip_bit(path, 40'000));
    if (fault == "missing") REQUIRE_OK(m.fs.remove(path));
    if (fault == "unreadable") m.fs.set_unreadable(path, true);

    REQUIRE_OK(m.open());
    CHECK(contents(*m.db) == before);
    const bool good = fault == "none";
    CHECK(m.db->stats().recovery.damaged_graphs == (good ? 0 : 1));
    CHECK(m.db->stats().collections.at("docs").graphs == (good ? 1 : 0));
    CHECK(m.files_like(".graph").size() == (good ? 1 : 0));
    REQUIRE_OK(m.open());
    CHECK(m.db->stats().recovery.damaged_graphs == 0);
    CHECK(contents(*m.db) == before);
  }
}

TEST_CASE("a request from the log that cannot fit the state is damage") {
  Bench b;
  must(b.commit(CreateCall{docs_spec("second")}));
  must(b.commit(DropCall{"second"}));
  State state(b.shared);
  store::Manifest manifest;
  manifest.schemas = {*b.schema()};
  manifest.next_collection = 3;  // 1 is "docs", 2 was dropped
  manifest.flushed_seq = 5;
  state.start(manifest);
  const uint64_t docs = b.schema()->collection;
  const auto code_of = [&](Request request) { return state.check_logged(std::move(request)).status().code(); };
  CHECK(code_of(DeleteRows{docs, {"a"}}) == Code::kOk);  // it can be gone already, see A5
  CHECK(code_of(DeleteRows{docs, {"a", ""}}) == Code::kDamaged);
  CHECK(code_of(DeleteRows{docs, {std::string(kMaxIdBytes + 1, 'x')}}) == Code::kDamaged);
  CHECK(code_of(DeleteRows{2, {"a"}}) == Code::kDamaged);
  CHECK(code_of(DropCollection{2}) == Code::kDamaged);
  CHECK(code_of(PutRows{2, {}}) == Code::kDamaged);
  CHECK(code_of(PutRows{docs, {StoredRow{"a", {}, {}, bytes_of("not metadata")}}}) == Code::kDamaged);
  store::Schema schema = *b.schema();
  CHECK(code_of(SetSchema{schema}) == Code::kDamaged);  // the same version again
  schema.collection = 2;                                // a number that was used
  schema.name = "third";
  schema.version = 6;
  CHECK(code_of(SetSchema{schema}) == Code::kDamaged);
  for (const uint64_t skipped : {uint64_t{4}, UINT64_MAX}) {  // found by the fuzz target "requests"
    schema.collection = skipped;
    CHECK(code_of(SetSchema{schema}) == Code::kDamaged);
  }
  schema.collection = 3;
  CHECK(code_of(SetSchema{schema}) == Code::kOk);
  schema.name = "docs";  // the name of another collection
  CHECK(code_of(SetSchema{schema}) == Code::kDamaged);
}

// The first open accepted this once, and the second open refused the segment that the first had written.
TEST_CASE("a logged metadata field that does not fit the rows is damage at the first open") {
  for (const filter::FieldType type : {filter::FieldType::kInt, filter::FieldType::kString}) {
    DocsMachine m;
    must(m.db->put("docs", {{"a", {}, {}, {{"year", value(2020)}}}}));
    must(m.db->flush());
    m.process_kill();
    const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
    store::Schema schema = manifest.schemas.at(0);
    schema.version = manifest.flushed_seq + 1;
    schema.fields.push_back({schema.next_field_id++, "year", static_cast<uint8_t>(type)});
    auto log = must(wal::LogWriter::create(m.fs, "db", {manifest.database_id, manifest.secret}, 90, manifest.epoch, manifest.first_group));
    ByteWriter payload;
    write_request(payload, SetSchema{schema});
    must(log.append(1, schema.version, 1, payload.span()));
    REQUIRE_OK(log.sync());
    if (type == filter::FieldType::kString) {
      check_refused(m, Code::kDamaged);
      CHECK(m.open().message().find("row a has a value in year") != std::string::npos);
      continue;
    }
    REQUIRE_OK(m.open());
    REQUIRE_OK(m.open());
    CHECK(m.db->stats().collections.at("docs").spec.fields.size() == 2);
  }
}

// Found by the fuzz target "requests": the next number was too high for the manifest, or 0 again.
TEST_CASE("a file number or an epoch that nobody can reach is damage, and the message names the file") {
  DocsMachine m;
  fill(m);
  m.process_kill();
  for (const char* name : {"18446744073709551614.wal", "18446744073709551614.seg", "2305843009213693953.graph"}) {
    CAPTURE(name);
    REQUIRE_OK(must(m.fs.create("db/" + std::string(name)))->sync(SyncKind::kFull));
    check_refused(m, Code::kDamaged);
    CHECK(m.open().message().find(name) != std::string::npos);
    delete_file(m, name);
  }
  const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  const wal::Identity identity{manifest.database_id, manifest.secret};
  const uint64_t next_group = manifest.first_group + 3;  // fill() has written three groups into the log
  for (const uint64_t epoch : {UINT64_MAX, (uint64_t{1} << 61) + 1}) {
    CAPTURE(epoch);
    must(wal::LogWriter::create(m.fs, "db", identity, 90, epoch, next_group));
    check_refused(m, Code::kDamaged);
    CHECK(m.open().message().find("00000090.wal: the epoch " + std::to_string(epoch)) != std::string::npos);
    delete_file(m, "00000090.wal");
  }
  store::Manifest high = manifest;
  high.generation = (uint64_t{1} << 61) + 1;
  REQUIRE_OK(store::publish_manifest(m.fs, "db", high));
  check_refused(m, Code::kDamaged);
  CHECK(m.open().message().starts_with("MANIFEST: the number " + std::to_string(high.generation)));
  REQUIRE_OK(store::publish_manifest(m.fs, "db", manifest));
  must(wal::LogWriter::create(m.fs, "db", identity, 90, uint64_t{1} << 61, next_group));
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().epoch > uint64_t{1} << 61);
}

TEST_CASE("a backup and its original get different epochs, and every epoch rises") {
  // Both start with the same files, as after a copy of the folder. Only the random numbers differ.
  std::map<uint64_t, int> met;
  for (const size_t skipped : {size_t{1000}, size_t{2000}}) {
    Machine m;
    REQUIRE_OK(m.open());
    uint64_t last = m.db->stats().epoch;
    Bytes others(skipped);
    m.random.fill(others);
    for (int i = 0; i < 40; ++i) {
      if (i % 4 == 3) {  // two opens end early, after they have written a new epoch
        m.fs.crash_at(m.fs.operations() + 12);
        CHECK_FALSE(m.open().ok());
        m.power_cut();
      }
      REQUIRE_OK(m.open());
      const uint64_t epoch = m.db->stats().epoch;
      CHECK(epoch > last);
      if (i % 4 != 3) CHECK(epoch - last <= 1'048'576);
      last = epoch;
      ++met[epoch];
    }
  }
  CHECK(met.size() == 80);
}
