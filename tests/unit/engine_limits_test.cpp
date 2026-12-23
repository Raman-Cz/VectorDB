// The engine at its limits: requests that are too large, a full disk and a full memory budget. It
// refuses in time, and it goes on when there is space again (docs/DESIGN.md sections 4 and 8).
#include <atomic>
#include <thread>

#include "engine/committer.h"
#include "engine_test_gate.h"
#include "engine_test_secret.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

CollectionSpec wide_spec(const std::string& name = "docs") {
  CollectionSpec spec = docs_spec();
  spec.name = name;
  spec.vectors = {{"v", 256, Metric::kDot, ""}};
  return spec;
}

// 20 rows with about 20 KiB of vectors together.
std::vector<Row> wide_rows(int part) {
  std::vector<Row> rows;
  for (int i = 0; i < 20; ++i) {
    rows.push_back({std::to_string(part) + "/" + std::to_string(i), {{"v", std::vector<float>(256, 1.0F + static_cast<float>(i))}}, {}, {}});
  }
  return rows;
}

bool run_flushes(Database& db) {
  bool ran = false;
  for (; possible(db, Step::kFlushBuild); ran = true) {
    REQUIRE_OK(db.run_step(Step::kFlushBuild));
    REQUIRE_OK(db.run_step(Step::kFlushPublish));
  }
  return ran;
}

// Puts rows until one is refused, and returns that answer. With flushes, it goes on until no flush
// makes room any more.
Status fill(Database& db, bool with_flushes) {
  for (int part = 0; part < 100'000; ++part) {
    const Status status = db.put("docs", wide_rows(part), Durability::kOs).status();
    const bool more_room = with_flushes && run_flushes(db);
    if (!status.ok() && !more_room) return status;
  }
  return {};
}

Options small_budget(Options options) {
  options.memory_budget = 4 << 20;
  return options;
}

Status refuse_new_logs(const std::string& what, const std::string& path) {
  if (what == "create" && path.ends_with(".wal")) return {Code::kResourceExhausted, "the test has a full disk"};
  return {};
}

}  // namespace

TEST_CASE("a set that is too large stops as soon as it passes the limit") {
  constexpr int kRows = 24;  // 96 MiB of text; the limit is 64 MiB
  Options options = manual_options();
  options.memory_budget = uint64_t{4} << 30;
  options.flush_bytes = options.log_flush_bytes = uint64_t{1} << 40;
  DocsMachine m(1, options);
  std::vector<RowChange> changes;
  for (int i = 0; i < kRows; ++i) {
    must(m.db->put("docs", {{"r" + std::to_string(i), {}, {{"body", std::string(4 << 20, ' ')}}, {}}}, Durability::kOs));
    changes.push_back({"r" + std::to_string(i), {}, {}, {{"n", value(7)}}});
  }
  must(m.db->flush());
  uint64_t before = m.fs.reads();
  must(m.db->set("docs", {changes[0]}, Durability::kOs));
  const uint64_t reads_of_one = m.fs.reads() - before;
  REQUIRE(reads_of_one > 0);
  must(m.db->flush());

  before = m.fs.reads();
  const uint64_t operations = m.fs.operations();
  const Status refused = m.db->set("docs", changes).status();
  CHECK_CODE(refused, Code::kTooLarge);
  CHECK(m.fs.reads() - before <= 16 * reads_of_one);
  CHECK(m.fs.operations() == operations);
  CHECK(m.number_of("r0") == 7);
  must(m.db->set("docs", {changes[1]}, Durability::kOs));  // the next one works
}
