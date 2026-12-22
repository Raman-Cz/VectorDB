// A full disk and a full memory: nothing is lost, and the database goes on.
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
  int refused = 0;
  int worked = 0;
  for (uint64_t extra = 0; extra < 80 * 1024; extra += 1024) {
    CAPTURE(extra);
    DocsMachine m;
    m.put("a", 1);
    must(m.db->flush());
    m.put("a", 2);
    m.put("b", 3);
    const std::string before = contents(*m.db);
    const std::vector<std::string> segments = m.files_like(".seg");
    m.fs.set_capacity(used_bytes(m) + extra);
    const Status flushed = m.db->flush().status();
    REQUIRE_FALSE(m.db->stats().read_only);
    CHECK(contents(*m.db) == before);
    if (flushed.ok()) {
      ++worked;
    } else {
      ++refused;
      CHECK_CODE(flushed, Code::kResourceExhausted);
      CHECK(m.db->stats().flushed_seq == 2);
      // A flush that cannot write its segment leaves no part of it.
      const Status again = m.db->flush().status();
      CHECK_CODE(again, Code::kResourceExhausted);
      CHECK(m.files_like(".seg").size() <= segments.size() + 1);
      m.fs.set_capacity(kWholeDisk);
      CHECK_CODE(m.db->put("docs", {numbered_row("c", 1)}).status(), Code::kResourceExhausted);
      CHECK_CODE(m.db->set("docs", {{"a", {}, {}, {{"n", value(9)}}}}).status(), Code::kResourceExhausted);
      CHECK(m.remove("zz").deleted == 0);  // deletes go on
      must(m.db->flush());
    }
    m.fs.set_capacity(kWholeDisk);
    m.put("c", 4);
    CHECK(m.number_of("a") == 2);
    CHECK(m.files_like(".seg").size() == 2);
    m.power_cut();
    REQUIRE_OK(m.open());
    CHECK(m.number_of("a") == 2);
    CHECK(m.number_of("c") == 4);
  }
  CHECK(refused > 5);
  CHECK(worked > 5);
}

TEST_CASE("the new segment of a flush that failed is deleted") {
  DocsMachine m;
  std::vector<Row> rows;
  for (int i = 0; i < 500; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(m.db->put("docs", rows));
  m.fs.set_capacity(used_bytes(m) + 24 * 1024);  // enough for a new log, too little for the segment
  CHECK_CODE(m.db->flush().status(), Code::kResourceExhausted);
  CHECK(m.files_like(".seg").empty());
  CHECK(m.db->stats().waiting_memtables == 1);
  CHECK(m.db->possible_steps().front() == Step::kFlushBuild);
  m.fs.set_capacity(kWholeDisk);
  must(m.db->flush());
  CHECK(m.db->stats().collections.at("docs").rows == 500);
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
  m.fs.set_capacity(used + (1 << 16));
  CHECK_CODE(m.db->remove("docs", {"a"}).status(), Code::kResourceExhausted);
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
