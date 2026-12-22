// From the memtable to files, step by step in manual mode. Requests arrive between the steps.
#include <algorithm>
#include <map>

#include "engine_test_bench.h"

using namespace vw;
using namespace vw::test;

namespace {

// Every put fills the memtable. So each put seals it, and nothing else does.
Options tiny_memtable() {
  Options options = manual_options();
  options.flush_bytes = 1;
  return options;
}

bool possible(const Database& db, Step step) {
  const std::vector<Step> steps = db.possible_steps();
  return std::ranges::find(steps, step) != steps.end();
}

uint64_t position(const std::vector<std::string>& trace, size_t from, const std::string& what) {
  for (size_t i = from; i < trace.size(); ++i) {
    if (trace[i].find(what) != std::string::npos) return i;
  }
  FAIL("the trace has no line with " << what);
  return 0;
}

}  // namespace

TEST_CASE("a flush moves every row into a segment and leaves one new log") {
  DocsMachine m;
  m.put("a", 1);
  m.put("b", 2);
  m.remove("b");
  const std::string before = contents(*m.db);
  const std::vector<std::string> old_logs = m.files_like(".wal");
  CHECK(must(m.db->flush()) == 4);
  CHECK(contents(*m.db) == before);
  const Stats stats = m.db->stats();
  CHECK(stats.flushed_seq == 4);
  CHECK(stats.durable_seq == 4);
  CHECK(stats.waiting_memtables == 0);
  CHECK(stats.collections.at("docs").segments == 1);
  CHECK(stats.collections.at("docs").deleted_rows == 0);  // b ended in the memtable
  CHECK(m.files_like(".seg").size() == 1);
  CHECK(m.files_like(".wal").size() == 1);
  CHECK(m.files_like(".wal") != old_logs);
  const uint64_t operations = m.fs.operations();
  CHECK(must(m.db->flush()) == 4);  // nothing new
  CHECK(m.fs.operations() == operations);
}

TEST_CASE("A5, S1: a delete that arrives while its row is flushed counts") {
  for (const bool cut_power : {false, true}) {
    DocsMachine m(1, tiny_memtable());
    must(m.db->put("docs", {numbered_row("a", 1), numbered_row("b", 1), numbered_row("c", 1)}));
    m.remove("a");  // between the seal and the build
    REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
    m.remove("b");  // between the build and the publish
    REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
    CHECK(m.number_of("a") == -1);
    CHECK(m.number_of("b") == -1);
    CHECK(m.number_of("c") == 1);
    CHECK(m.db->stats().collections.at("docs").deleted_rows == 2);
    if (cut_power) m.power_cut();
    REQUIRE_OK(m.open());
    CHECK(m.number_of("a") == -1);
    CHECK(m.number_of("b") == -1);
    CHECK(m.number_of("c") == 1);
  }
}

TEST_CASE("S10: a row that is replaced while its old version is flushed always exists once") {
  DocsMachine m(1, tiny_memtable());
  m.put("a", 1);
  CHECK(possible(*m.db, Step::kFlushBuild));
  int n = 1;
  const auto replace_and_check = [&] {
    m.put("a", ++n);
    CHECK(m.number_of("a") == n);
    CHECK(m.db->stats().collections.at("docs").rows == 1);
  };
  replace_and_check();
  REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
  replace_and_check();
  REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
  CHECK(m.number_of("a") == n);
  while (possible(*m.db, Step::kFlushBuild)) {
    REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
    CHECK(m.number_of("a") == n);
    REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
    CHECK(m.number_of("a") == n);
  }
  m.power_cut();
  REQUIRE_OK(m.open());
  CHECK(m.number_of("a") == n);
}

TEST_CASE("A2-2: a mark reaches the manifest only after the request that made it is synced") {
  for (uint64_t seed = 1; seed <= 20; ++seed) {
    DocsMachine m(seed, tiny_memtable());
    m.put("a", 1);
    REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
    m.put("a", 2, Durability::kOs);
    REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
    m.power_cut();
    REQUIRE_OK(m.open());
    CHECK(m.number_of("a") == 2);  // the publish has synced the log
  }
}

TEST_CASE("a collection that is dropped and created again while its flush runs starts empty") {
  for (const bool drop_before_build : {true, false}) {
    for (const bool cut_power : {false, true}) {
      DocsMachine m(1, tiny_memtable());
      m.put("a", 1);
      if (!drop_before_build) REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
      must(m.db->drop_collection("docs"));
      must(m.db->create_collection(docs_spec()));
      if (drop_before_build) REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
      m.put("b", 2);
      REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
      CHECK(m.number_of("a") == -1);
      CHECK(m.number_of("b") == 2);
      if (cut_power) {
        m.power_cut();
        REQUIRE_OK(m.open());
      } else {
        must(m.db->flush());
      }
      CHECK(m.number_of("a") == -1);
      CHECK(m.number_of("b") == 2);
      CHECK(m.db->stats().collections.at("docs").rows == 1);
      CHECK(m.files_like(".seg").size() == 1);  // the files of the dropped one are gone
    }
  }
}

TEST_CASE("D27: the files of a dropped collection leave the folder with the next flush") {
  DocsMachine m;
  m.put("a", 1);
  must(m.db->flush());
  CHECK(m.files_like(".seg").size() == 1);
  must(m.db->drop_collection("docs"));
  CHECK(m.files_like(".seg").size() == 1);
  must(m.db->flush());
  CHECK(m.files_like(".seg").empty());
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().collections.empty());
}

TEST_CASE("A9: a schema that changes while a flush runs is not a part of that flush") {
  for (const bool cut_power : {false, true}) {
    DocsMachine m(1, tiny_memtable());
    m.put("a", 1);
    REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
    SchemaChange add;
    add.add_vector = VectorFieldSpec{"w", 1, Metric::kL2, ""};
    must(m.db->change_schema("docs", add));
    must(m.db->create_collection(docs_spec("more")));
    REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
    const std::string before = contents(*m.db);
    if (cut_power) {
      m.power_cut();
    } else {
      m.process_kill();
    }
    REQUIRE_OK(m.open());
    CHECK(contents(*m.db) == before);
  }
}

TEST_CASE("A2-8: the number of a dropped collection is not given again") {
  DocsMachine m;
  must(m.db->create_collection(docs_spec("gone")));
  must(m.db->drop_collection("gone"));
  must(m.db->flush());
  REQUIRE_OK(m.open());
  CHECK(must(store::read_manifest(m.fs, "db")).next_collection == 3);
  must(m.db->create_collection(docs_spec("next")));
  must(m.db->flush());
  const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  CHECK(manifest.next_collection == 4);
  CHECK(manifest.schemas.back().collection == 3);
}

TEST_CASE("two sealed memtables wait. Then puts are refused, and deletes still work") {
  DocsMachine m(1, tiny_memtable());
  m.put("a", 1);
  m.put("b", 2);
  CHECK(m.db->stats().waiting_memtables == 2);
  m.put("c", 3);  // it fills the third one
  const uint64_t seq = m.db->stats().seq;
  CHECK_CODE(m.db->put("docs", {numbered_row("d", 4)}).status(), Code::kResourceExhausted);
  CHECK_CODE(m.db->set("docs", {{"a", {}, {}, {{"n", value(9)}}}}).status(), Code::kResourceExhausted);
  CHECK(m.db->stats().seq == seq);
  CHECK(m.remove("a").deleted == 1);
  REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
  REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
  m.put("d", 4);
  CHECK(must(m.db->flush()) == m.db->stats().seq);
  CHECK(m.db->stats().waiting_memtables == 0);
  for (const auto& [id, n] : std::map<std::string, int>{{"a", -1}, {"b", 2}, {"c", 3}, {"d", 4}}) CHECK(m.number_of(id) == n);
}

TEST_CASE("a large memtable becomes several segments") {
  Options options = manual_options();
  options.max_segment_rows = 3;
  DocsMachine m(1, options);
  for (int i = 0; i < 8; ++i) m.put("r" + std::to_string(i), i);
  const std::string before = contents(*m.db);
  must(m.db->flush());
  CHECK(m.db->stats().collections.at("docs").segments == 3);
  CHECK(contents(*m.db) == before);
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
}

TEST_CASE("A1, A2: at a rotation, the old log and the name of the new one are safe before the next group") {
  DocsMachine m(1, tiny_memtable());
  const size_t from = m.fs.trace().size();
  m.put("a", 1, Durability::kOs);  // it fills the memtable, so the log is rotated
  m.put("b", 2, Durability::kOs);
  const std::vector<std::string> trace = m.fs.trace();
  const std::vector<std::string> logs = m.files_like(".wal");
  REQUIRE(logs.size() == 3);
  const uint64_t group = position(trace, from, "write");
  const uint64_t old_sync = position(trace, group, "sync");
  const uint64_t created = position(trace, group, "create");
  CHECK(trace[old_sync].find(logs[0]) != std::string::npos);
  CHECK(trace[created].find(logs[1]) != std::string::npos);
  CHECK(old_sync < created);
}

TEST_CASE("A2: a later request never survives an earlier one across a rotation") {
  for (uint64_t seed = 1; seed <= 30; ++seed) {
    DocsMachine m(seed, tiny_memtable());
    m.put("a", 1, Durability::kOs);
    m.put("b", 2, Durability::kDisk);  // in the next log
    m.power_cut();
    REQUIRE_OK(m.open());
    CHECK(m.number_of("a") == 1);
    CHECK(m.number_of("b") == 2);
  }
}

TEST_CASE("a long log starts a flush, and so does an old delete") {
  Options options = manual_options();
  options.log_flush_bytes = 64 << 10;
  DocsMachine m(1, options);
  int puts = 0;
  while (!possible(*m.db, Step::kFlushBuild) && puts < 100) m.put("a", ++puts);
  CHECK(puts > 5);
  CHECK(puts < 20);
  must(m.db->flush());
  // C-M8: the log holds the old version of a row until a flush. It must not stay for ever.
  m.put("a", 1000);
  CHECK_FALSE(possible(*m.db, Step::kFlushBuild));
  m.clock.advance(options.purge_age_ms);
  m.put("b", 1);
  CHECK(possible(*m.db, Step::kFlushBuild));
}

TEST_CASE("a write is synced after 1 second at most, and a quiet log is sealed after 200 ms") {
  Bench b;
  must(b.commit(b.put("a", 1), Durability::kOs));
  CHECK(b.committer().view().durable_seq == 1);
  CHECK(b.committer().ms_until_timer() == kSealAfterMs);
  REQUIRE_OK(b.committer().run_timers());
  CHECK(b.committer().has_unsynced());
  for (int i = 0; i < 9; ++i) {  // always less than 200 ms between two writes
    b.clock.advance(100);
    must(b.commit(b.put("a", 2 + i), Durability::kOs));
    REQUIRE_OK(b.committer().run_timers());
  }
  CHECK(b.committer().has_unsynced());
  b.clock.advance(100);
  CHECK(b.committer().ms_until_timer() == 0);
  REQUIRE_OK(b.committer().run_timers());
  CHECK_FALSE(b.committer().has_unsynced());
  CHECK(b.committer().view().durable_seq == 11);
  CHECK(b.committer().can_seal_log());
  b.clock.advance(100);
  REQUIRE_OK(b.committer().run_timers());
  CHECK_FALSE(b.committer().can_seal_log());
  CHECK(b.committer().ms_until_timer() == std::nullopt);  // a quiet database does nothing
  b.fs.power_cut();
  Shared again(b.env, "db", manual_options());
  CHECK(must(open_folder(again)).report.replayed_requests == 11);
}

TEST_CASE("the steps of the log are possible when there is something to do") {
  DocsMachine m;
  m.put("a", 1);
  CHECK(m.db->possible_steps() == std::vector<Step>{Step::kSeal});
  m.put("a", 2, Durability::kOs);
  CHECK(m.db->stats().durable_seq == 2);
  CHECK(m.db->possible_steps() == std::vector<Step>{Step::kLogSync, Step::kSeal});
  REQUIRE_OK(m.db->run_step(Step::kLogSync));
  CHECK(m.db->stats().durable_seq == 3);
  REQUIRE_OK(m.db->run_step(Step::kSeal));
  CHECK(m.db->possible_steps().empty());
  CHECK_CODE(m.db->run_step(Step::kSeal), Code::kInvalidArgument);
  CHECK_CODE(m.db->run_step(Step::kFlushPublish), Code::kInvalidArgument);
}
