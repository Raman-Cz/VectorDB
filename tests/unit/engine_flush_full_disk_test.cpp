// A full disk and a full memory: nothing is lost, and the database goes on.
#include <map>

#include "engine_test_bench.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint64_t kWholeDisk = uint64_t{1} << 40;

uint64_t used_bytes(Machine& m) {
  uint64_t total = 0;
  for (const auto& [name, bytes] : m.disk()) total += bytes.size();
  return total;
}

}  // namespace

TEST_CASE("a flush that meets a full disk changes nothing and works later") {
  std::map<std::string, int> ends;
  for (uint64_t extra = 0; extra < 40 * 1024; extra += 512) {
    for (uint64_t seed = 1; seed <= 6; ++seed) {
      CAPTURE(extra);
      CAPTURE(seed);
      DocsMachine m(seed);
      m.put("a", 1);
      must(m.db->flush());
      m.put("a", 2);
      m.put("b", 3);
      const std::string before = contents(*m.db);
      m.fs.set_capacity(used_bytes(m) + extra);
      Status flushed = m.db->flush().status();
      CHECK(contents(*m.db) == before);
      for (int i = 0; i < 3 && flushed.code() == Code::kResourceExhausted; ++i) {
        CHECK(m.db->stats().flushed_seq == 2);
        flushed = m.db->flush().status();  // it can work now: deleted files give their space back
        CHECK(contents(*m.db) == before);
      }
      const bool full = flushed.code() == Code::kResourceExhausted;
      m.fs.set_capacity(kWholeDisk);
      if (full) {
        CHECK_CODE(m.db->put("docs", {numbered_row("c", 1)}).status(), Code::kResourceExhausted);
        CHECK_CODE(m.db->set("docs", {{"a", {}, {}, {{"n", value(9)}}}}).status(), Code::kResourceExhausted);
        CHECK(m.remove("b").deleted == 1);  // deletes go on
        must(m.db->flush());
      }
      if (m.db->stats().read_only) {
        // The full disk refused to remove a new log or MANIFEST.tmp, so nobody knows what is on it.
        const std::string reason = m.db->stats().read_only_reason;
        CHECK((reason.find(".wal") != std::string::npos || reason.find("MANIFEST.tmp") != std::string::npos));
        ++ends["read-only"];
      } else {
        ++ends[full ? "full" : "worked"];
        m.put("c", 4);
        CHECK(m.files_like(".seg").size() == 2);  // no part of a failed flush is left
        CHECK(m.files_like(".wal").size() == 1);
      }
      const std::string last = contents(*m.db);
      m.power_cut();
      REQUIRE_OK(m.open());
      CHECK(contents(*m.db) == last);
    }
  }
  for (const auto& [end, count] : ends) MESSAGE(end << ": " << count);
  CHECK(ends["full"] > 20);
  CHECK(ends["worked"] > 20);
}

TEST_CASE("the new segment of a flush that failed is deleted") {
  DocsMachine m;
  std::vector<Row> rows;
  for (int i = 0; i < 500; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(m.db->put("docs", rows));
  m.fs.set_capacity(used_bytes(m) + 24 * 1024);  // enough for a new log, too little for the segment
  CHECK_CODE(m.db->flush().status(), Code::kResourceExhausted);
  CHECK(m.files_like(".seg").empty());
  CHECK(m.fs.trace().back().find("sync folder") != std::string::npos);  // only this gives the space back
  CHECK(m.db->stats().waiting_memtables == 1);
  CHECK(m.db->possible_steps().front() == Step::kFlushBuild);
  m.fs.set_capacity(kWholeDisk);
  must(m.db->flush());
  CHECK(m.db->stats().collections.at("docs").rows == 500);
}

TEST_CASE("a file that a full disk does not delete is deleted later") {
  int refused = 0;
  for (uint64_t seed = 1; seed <= 20; ++seed) {
    CAPTURE(seed);
    Bench b(manual_options(), seed);
    b.shared.unused.add("00000900.seg");
    auto file = must(b.fs.create("db/00000900.seg"));
    REQUIRE_OK(file->write_at(0, Bytes(4096)));
    REQUIRE_OK(file->sync(SyncKind::kFull));
    uint64_t used = 0;
    for (const std::string& name : must(b.fs.list("db"))) used += b.fs.content("db/" + name).value_or(Bytes()).size();
    b.fs.set_capacity(used);
    REQUIRE_OK(b.committer().note_failed_flush(Status(Code::kResourceExhausted, "test")));
    const bool is_there = b.fs.content("db/00000900.seg").has_value();
    CHECK(is_there != b.shared.unused.empty());
    if (!is_there) continue;
    ++refused;
    b.fs.set_capacity(kWholeDisk);
    REQUIRE_OK(b.committer().run_timers());
    CHECK(b.fs.content("db/00000900.seg").has_value());  // too early
    b.clock.advance(kRetryAfterMs);
    CHECK(b.committer().ms_until_timer() == 0);
    REQUIRE_OK(b.committer().run_timers());
    CHECK_FALSE(b.fs.content("db/00000900.seg").has_value());
    CHECK(b.shared.unused.empty());
  }
  CHECK(refused > 3);
}

TEST_CASE("an open that meets a full disk changes nothing and works later") {
  int refused = 0;
  for (uint64_t extra = 0; extra < 80 * 1024; extra += 1024) {
    CAPTURE(extra);
    DocsMachine m;
    m.put("a", 1);
    must(m.db->flush());
    m.put("a", 2);
    m.put("b", 3);
    const std::string before = contents(*m.db);
    m.process_kill();
    m.fs.set_capacity(used_bytes(m) + extra);
    const Status opened = m.open();
    if (!opened.ok()) {
      ++refused;
      CHECK_CODE(opened, Code::kResourceExhausted);
    }
    m.db.reset();
    m.fs.set_capacity(kWholeDisk);
    if (extra % 2048 == 0) m.power_cut();
    REQUIRE_OK(m.open());
    CHECK(contents(*m.db) == before);
    CHECK(m.files_like(".wal").size() == 1);
  }
  CHECK(refused > 5);
}

TEST_CASE("A12: a write without enough free disk is refused before the log") {
  DocsMachine m;
  m.put("a", 1);
  m.put("a2", 1);
  must(m.db->create_collection(docs_spec("other")));
  REQUIRE_OK(m.db->close());
  m.options.min_free_disk = 1 << 20;
  m.options.min_free_for_deletes = 1 << 16;
  REQUIRE_OK(m.open());
  const uint64_t used = used_bytes(m);
  m.fs.set_capacity(used + (1 << 20) + 1000);
  const uint64_t operations = m.fs.operations();
  CHECK_CODE(m.db->put("docs", {numbered_row("b", 1)}).status(), Code::kResourceExhausted);
  CHECK_CODE(m.db->set("docs", {{"a", {}, {}, {{"n", value(9)}}}}).status(), Code::kResourceExhausted);
  CHECK_CODE(m.db->create_collection(docs_spec("more")).status(), Code::kResourceExhausted);
  CHECK(m.fs.operations() == operations);
  CHECK(m.remove("a").deleted == 1);
  must(m.db->drop_collection("other"));  // a drop frees space, as a delete does
  m.fs.set_capacity(used + (1 << 16));
  CHECK_CODE(m.db->remove("docs", {"a2"}).status(), Code::kResourceExhausted);
  CHECK(m.number_of("a2") == 1);
  CHECK_FALSE(m.db->stats().read_only);
  m.fs.set_capacity(kWholeDisk);
  m.put("b", 1);
}

TEST_CASE("S4 of review C: a full memory refuses puts and takes deletes") {
  Options options = manual_options();
  options.memory_budget = 4 << 20;
  DocsMachine m(1, options);
  const std::string text(50'000, 'x');
  int accepted = 0;
  Status last;
  for (; accepted < 200; ++accepted) {
    last = m.db->put("docs", {{"r" + std::to_string(accepted), {}, {{"body", text}}, {}}}).status();
    if (!last.ok()) break;
  }
  CHECK_CODE(last, Code::kResourceExhausted);
  CHECK(accepted > 5);
  CHECK(m.db->stats().collections.at("docs").rows == static_cast<uint64_t>(accepted));
  CHECK(m.db->stats().memory_used <= options.memory_budget);
  std::vector<std::string> ids;
  for (int i = 0; i < accepted; ++i) ids.push_back("r" + std::to_string(i));
  CHECK(must(m.db->remove("docs", ids)).deleted == static_cast<uint64_t>(accepted));
  must(m.db->flush());  // the memtable goes away, and its memory with it
  CHECK(m.db->stats().memory_used < options.memory_budget / 4);
  REQUIRE_OK(m.db->put("docs", {{"r", {}, {{"body", text}}, {}}}).status());
}

TEST_CASE("a put that finds no memory starts a flush, because a memtable reserves more than it needs") {
  Options options = manual_options();
  options.memory_budget = 4 << 20;
  DocsMachine m(1, options);
  int accepted = 0;
  Status last;
  for (; accepted < 100'000; ++accepted) {
    last = m.db->put("docs", {numbered_row("r" + std::to_string(accepted), accepted)}, Durability::kOs).status();
    if (!last.ok()) break;
  }
  CHECK_CODE(last, Code::kResourceExhausted);
  CHECK(m.db->stats().waiting_memtables == 1);
  // The memtable is empty now, so the next refusals start nothing.
  for (int i = 0; i < 3; ++i) static_cast<void>(m.db->put("docs", {numbered_row("x", 1)}).status());
  REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
  REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
  m.put("more", 1);
  CHECK(m.db->stats().collections.at("docs").rows >= static_cast<uint64_t>(accepted));
}
