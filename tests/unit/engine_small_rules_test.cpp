// Small rules of the write side. A review changed each of them, and no test noticed it.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "engine_test_bench.h"
#include "engine_test_gate.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

store::SegmentEntry only_entry(Bench& b) {
  const store::Manifest manifest = must(store::read_manifest(b.fs, "db"));
  REQUIRE(manifest.segments.size() == 1);
  return manifest.segments[0];
}

uint64_t used_bytes(SimFs& fs) {
  uint64_t used = 0;
  for (const std::string& name : must(fs.list("db"))) used += fs.content("db/" + name).value_or(Bytes()).size();
  return used;
}

// Refuses to create files with this ending, as a full disk or too many open files do. Counts the
// tries. The tries before number `first` work.
struct Refusal {
  Refusal(GateFs& fs, std::string ending, int first = 1) : fs_(fs) {
    fs.set([this, ending = std::move(ending), first](const std::string& what, const std::string& path) {
      if (what != "create" || !path.ends_with(ending) || ++tries < first) return Status();
      return Status(Code::kResourceExhausted, "the test has a full disk");
    });
  }
  ~Refusal() { fs_.open_all(); }
  Refusal(const Refusal&) = delete;
  Refusal& operator=(const Refusal&) = delete;
  std::atomic<int> tries{0};

 private:
  GateFs& fs_;
};

}  // namespace

// --- The age of a delete ---

TEST_CASE("the oldest delete in the log starts a flush at the purge age, and later deletes do not move it") {
  Bench b;
  must(b.commit(b.put({numbered_row("a", 1), numbered_row("b", 2), numbered_row("c", 3)})));
  must(b.commit(b.remove({"a"})));
  b.clock.advance(b.shared.options.purge_age_ms / 2);
  must(b.commit(b.remove({"b"})));
  CHECK_FALSE(b.committer().wants_flush());
  b.clock.advance(b.shared.options.purge_age_ms / 2);
  CHECK(b.committer().wants_flush());
  b.flush();
  // The next log has no delete, so no age counts there.
  must(b.commit(b.put("d", 4)));
  b.clock.advance(2 * b.shared.options.purge_age_ms);
  CHECK_FALSE(b.committer().wants_flush());
}

TEST_CASE("a dropped vector field counts as a delete") {
  Bench b;
  SchemaChange add;
  add.add_vector = VectorFieldSpec{"v2", 2, Metric::kDot, ""};
  must(b.commit(ChangeCall{"docs", add}));
  must(b.commit(b.put("a", 1)));
  SchemaChange drop;
  drop.drop_vector = "v2";
  must(b.commit(ChangeCall{"docs", drop}));
  CHECK_FALSE(b.committer().wants_flush());
  b.clock.advance(b.shared.options.purge_age_ms);
  CHECK(b.committer().wants_flush());
}

TEST_CASE("a segment has the time of its own oldest mark, and not of a row that was gone before") {
  Bench b;
  must(b.commit(b.put({numbered_row("a", 1), numbered_row("b", 2), numbered_row("c", 3)})));
  must(b.commit(b.remove({"a"})));  // this row never reaches the segment
  b.seal();
  FlushResult built = must(build_flush(b.shared, b.committer().oldest_sealed()));
  b.clock.advance(5'000);
  const uint64_t time = b.clock.wall_ms();
  must(b.commit(b.remove({"b"})));
  b.clock.advance(5'000);
  must(b.commit(b.remove({"c"})));
  REQUIRE_OK(b.committer().publish_flush(built));
  // The marks are younger than the flushed_seq, so only the next publish stores them.
  b.flush();
  const store::SegmentEntry entry = only_entry(b);
  CHECK(entry.marks.size() == 2);
  CHECK(entry.oldest_mark_ms == time);
}

// --- Memory and disk ---

TEST_CASE("a sealed memtable gives back what it reserved too much") {
  Bench b;
  std::vector<Row> rows;
  for (int i = 0; i < 2'000; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(b.commit(b.put(rows)));
  const uint64_t before = b.shared.budget->used();
  b.seal();
  const uint64_t real = b.committer().oldest_sealed()->tables.begin()->second->rows.memory_bytes();
  CHECK(b.shared.budget->used() == real);
  CHECK(before > real);
}

TEST_CASE("when puts are refused for the memory, one merge of the largest size can still start") {
  Options options = manual_options();
  options.memory_budget = uint64_t{16} << 20;
  Bench b(options);
  Status put;
  for (int i = 0; put.ok(); ++i) {
    std::vector<Row> rows;
    for (int j = 0; j < 100; ++j) rows.push_back(numbered_row(std::to_string(i) + "/" + std::to_string(j), j));
    put = b.commit(b.put(rows)).status();
  }
  CHECK_CODE(put, Code::kResourceExhausted);
  const auto merge = b.shared.budget->reserve(b.shared.max_segment_bytes(), options.memory_budget / 64);
  CHECK(merge.ok());
  CHECK(must(b.commit(b.remove({"0/1"}))).deleted == 1);
}

TEST_CASE("one group of many puts leaves the disk space free that is kept") {
  Options options = manual_options();
  options.min_free_disk = uint64_t{1} << 20;
  options.min_free_for_deletes = uint64_t{1} << 19;
  Bench b(options);
  const std::string text(50'000, 'x');
  std::vector<std::future<Result<WriteResult>>> answers;
  for (int i = 0; i < 20; ++i) answers.push_back(b.wait(b.put({{"r" + std::to_string(i), {}, {{"body", text}}, {}}})));
  b.fs.set_capacity(used_bytes(b.fs) + options.min_free_disk + 10 * text.size());
  CHECK(b.commit_all() <= 2);
  int taken = 0;
  for (auto& answer : answers) taken += answer.get().ok() ? 1 : 0;
  CHECK(taken >= 5);
  CHECK(taken <= 10);
  CHECK(must(b.fs.free_space("db")) >= options.min_free_disk);
}

// --- After a full disk ---

TEST_CASE("after a flush that worked again, puts wait for the next one and are not refused") {
  Options options = manual_options();
  options.manual = false;
  options.flush_bytes = 1;
  Bench b(options);
  must(b.commit(b.put("a", 1)));
  b.seal();
  REQUIRE_OK(b.committer().note_failed_flush(Status(Code::kResourceExhausted, "test")));
  CHECK_CODE(b.commit(b.put("b", 2)).status(), Code::kResourceExhausted);
  b.flush();
  for (const char* id : {"c", "d"}) {
    must(b.commit(b.put(id, 1)));
    b.seal();
  }
  must(b.commit(b.put("e", 1)));
  auto waits = b.wait(b.put("f", 1));
  CHECK(b.commit_once() == 1);
  b.flush();
  b.commit_all();
  must(waits.get());
}

TEST_CASE("a memtable that cannot be sealed on a full disk refuses puts, and deletes go on") {
  GateMachine m;
  must(m.db->put("docs", {numbered_row("a", 1)}));
  {
    const Refusal full(m.fs, ".wal");
    CHECK_CODE(m.db->flush().status(), Code::kResourceExhausted);
    CHECK(full.tries == 1);
  }
  CHECK_CODE(m.db->put("docs", {numbered_row("b", 2)}).status(), Code::kResourceExhausted);
  CHECK(must(m.db->remove("docs", {"a"})).deleted == 1);
  must(m.db->flush());
  must(m.db->put("docs", {numbered_row("b", 2)}));
}

TEST_CASE("an old file that is gone already leaves the list") {
  Bench b;
  b.shared.unused.add("00000900.seg");
  REQUIRE_OK(delete_unused(b.shared));
  CHECK(b.shared.unused.empty());
}

TEST_CASE("on a full disk, a flush is tried about once in a second, and it comes back without a call") {
  for (const char* ending : {".seg", ".wal"}) {  // the build fails, or the seal of the memtable
    CAPTURE(ending);
    GateMachine m(threaded(1 << 20));
    const uint64_t seq = must(m.db->put("docs", {numbered_row("a", 1)})).seq;
    const auto start = std::chrono::steady_clock::now();
    {
      const Refusal full(m.fs, ending);
      CHECK_CODE(m.db->flush().status(), Code::kResourceExhausted);
      std::this_thread::sleep_for(std::chrono::milliseconds(3 * kRetryAfterMs));
      const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
      CHECK(full.tries >= 2);
      CHECK(full.tries <= seconds + 2);
    }
    CHECK(becomes_true([&] { return m.db->stats().flushed_seq >= seq; }));
    const auto wait = std::chrono::steady_clock::now() - start;
    if (kFastBuild) CHECK(wait < std::chrono::milliseconds(3 * kRetryAfterMs + 10'000));
  }
}

// --- Opening ---

TEST_CASE("a log with requests next to a manifest that knows no log is damage") {
  Machine m;
  REQUIRE_OK(m.fs.create_folder("db"));
  store::Manifest manifest;
  manifest.epoch = 7;
  REQUIRE_OK(store::publish_manifest(m.fs, "db", manifest));
  auto log = must(wal::LogWriter::create(m.fs, "db", {manifest.database_id, manifest.secret}, 1, 7, 1));
  {
    const auto files = m.disk();
    Machine copy;  // only a header: the first open had not ended
    REQUIRE_OK(copy.fs.create_folder("db"));
    for (const auto& [name, bytes] : files) REQUIRE_OK(must(copy.fs.create("db/" + name))->write_at(0, bytes));
    REQUIRE_OK(copy.open());
  }
  ByteWriter payload;
  write_request(payload, DeleteRows{1, {"a"}});
  must(log.append(1, 1, 1, payload.span()));
  REQUIRE_OK(log.sync());
  CHECK_CODE(m.open(), Code::kDamaged);
}

TEST_CASE("an open that meets a full disk leaves no new segment") {
  // An open publishes the manifest before it writes the first segment, and again at its end.
  const std::vector<std::pair<const char*, int>> refusals = {{".seg", 1}, {".seg", 2}, {".wal", 1}, {"MANIFEST.tmp", 1}, {"MANIFEST.tmp", 2}};
  for (const auto& [ending, first] : refusals) {
    CAPTURE(ending);
    CAPTURE(first);
    GateMachine m;
    must(m.db->create_collection(docs_spec("second")));
    for (const char* name : {"docs", "second"}) must(m.db->put(name, {numbered_row("a", 1)}));
    REQUIRE_OK(m.db->close());
    {
      const Refusal full(m.fs, ending, first);
      CHECK_CODE(m.open(), Code::kResourceExhausted);
      CHECK(full.tries == first);
    }
    CHECK(m.count(".seg") == 0);
  }
}

TEST_CASE("the first reason for the end of the writing stays") {
  Health health;
  health.stop_writing(Status(Code::kIoError, "the first"));
  health.stop_writing(Status(Code::kIoError, "the second"));
  CHECK(health.reason().find("the first") != std::string::npos);
  CHECK(health.reason().find("the second") == std::string::npos);
}

TEST_CASE("an `os` write that changes nothing says `disk` if everything is safe") {
  Bench b;
  must(b.commit(b.put("a", 1)));
  CHECK(must(b.commit(b.remove({"nobody"}), Durability::kOs)).durability == Durability::kDisk);
  must(b.commit(b.put("b", 1), Durability::kOs));
  CHECK(must(b.commit(b.remove({"nobody"}), Durability::kOs)).durability == Durability::kOs);
}

TEST_CASE("after a worker has failed in the middle of a group, the log gets no write and no sync") {
  for (const bool before_the_sync : {false, true}) {
    CAPTURE(before_the_sync);
    Bench b;
    must(b.commit(b.put("a", 1)));
    const uint64_t syncs = b.syncs();
    const auto stop = [&] { b.shared.health.stop_writing(Status(Code::kIoError, "a worker")); };
    if (before_the_sync) b.watched.watch(stop);  // at the write of the group
    else stop();
    const uint64_t operations = b.fs.operations();
    const Status put = b.commit(b.put("b", 2)).status();
    CHECK_CODE(put, before_the_sync ? Code::kOutcomeUnknown : Code::kReadOnly);
    CHECK(b.syncs() == syncs);
    CHECK(b.fs.operations() == operations + (before_the_sync ? 1 : 0));
    b.watched.watch(nullptr);
  }
}
