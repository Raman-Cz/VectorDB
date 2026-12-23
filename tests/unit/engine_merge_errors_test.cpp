// Merges that cannot start or cannot end: no memory, no disk space, damage, and the wait after an error.
#include <algorithm>
#include <utility>

#include "engine_test_bench.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("a merge reserves its share of the memory before it starts, and gives it back") {
  Bench bench;
  std::vector<Row> rows;
  for (int i = 1; i <= 5; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(bench.commit(bench.put(rows)));
  bench.flush();
  must(bench.commit(bench.remove({"r1"})));
  {
    const uint64_t left = bench.shared.budget->limit() - bench.shared.budget->used() - bench.shared.options.memory_budget / 64;
    const Reservation others = must(bench.shared.budget->reserve(left - 100));
    const uint64_t operations = bench.fs.operations();
    const Status refused = build_rewrite(bench.shared, bench.next_rewrite()).status();
    CHECK_CODE(refused, Code::kResourceExhausted);
    CHECK(refused.message().starts_with("a merge has not started: memory budget is full: "));  // stats show it
    CHECK(bench.fs.operations() == operations);  // no file was started
  }
  REQUIRE_OK(bench.committer().publish_job(bench.build_next_job()));
  bench.flush();
  uint64_t memory = 0;
  for (const auto& source : bench.view()->snapshot.collections.at("docs")->sources) memory += source->memory_bytes();
  CHECK(bench.shared.budget->used() == memory);
}

TEST_CASE("a merge leaves the disk space free that deletes need") {
  Options options = manual_options();
  options.min_free_for_deletes = 1 << 20;
  Bench bench(options);
  std::vector<Row> rows;
  for (int i = 1; i <= 5; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(bench.commit(bench.put(rows)));
  bench.flush();
  must(bench.commit(bench.remove({"r1"})));
  const Rewrite work = bench.next_rewrite();
  constexpr uint64_t kWholeDisk = uint64_t{1} << 40;
  bench.fs.set_capacity(kWholeDisk);
  const uint64_t used = kWholeDisk - must(bench.fs.free_space("db"));
  const uint64_t needed = live_bytes(work) + options.min_free_for_deletes;

  bench.fs.set_capacity(used + needed - 1);
  const uint64_t operations = bench.fs.operations();
  CHECK_CODE(build_rewrite(bench.shared, work).status(), Code::kResourceExhausted);
  CHECK(bench.fs.operations() == operations);  // no file was started
  bench.fs.set_capacity(used + needed);
  REQUIRE_OK(bench.committer().publish_job(must(build_rewrite(bench.shared, work))));
  CHECK(bench.number_of("r2") == 2);
}

TEST_CASE("a merge without memory is not started, stats say why, and it runs when there is memory again") {
  DocsMachine m;
  std::vector<Row> rows;
  for (int i = 1; i <= 100; ++i) {
    rows.push_back(numbered_row("r" + std::to_string(i), i));
    rows.back().metadata["m"] = value(std::string(1000, 'm'));
  }
  must(m.db->put("docs", rows));
  must(m.db->flush());
  std::vector<std::string> gone;
  for (int i = 1; i <= 30; ++i) gone.push_back("r" + std::to_string(i));
  must(m.db->remove("docs", gone));
  must(m.db->flush());
  const std::vector<std::string> files = m.files_like(".seg");

  // The next open gets a smaller budget. The segment alone fills most of it.
  const uint64_t large_budget = m.options.memory_budget;
  m.options.memory_budget = m.db->stats().memory_used * 5 / 4;
  REQUIRE_OK(m.open());
  const std::string before = contents(*m.db);
  CHECK_CODE(m.db->run_step(Step::kMergeBuild), Code::kResourceExhausted);
  CHECK(m.db->stats().job_error.find("a merge has not started: memory budget is full") != std::string::npos);
  CHECK_FALSE(m.db->stats().read_only);
  CHECK(m.files_like(".seg") == files);
  CHECK(contents(*m.db) == before);

  m.options.memory_budget = large_budget;
  REQUIRE_OK(m.open());
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  CHECK(m.db->stats().job_error.empty());
  CHECK(m.files_like(".seg") != files);
  CHECK(contents(*m.db) == before);
}

TEST_CASE("a merge that fails waits longer after each failure") {
  Options options = manual_options();
  options.manual = false;  // only the waits need this; the bench has no threads
  Bench bench(options);
  std::vector<Row> rows;
  for (int i = 1; i <= 5; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(bench.commit(bench.put(rows)));
  bench.flush();
  must(bench.commit(bench.remove({"r1"})));
  Committer& committer = bench.committer();
  const uint64_t source = bench.segments().at(0);
  uint64_t expected = kRetryAfterMs;
  for (int i = 0; i < 4; ++i) {
    REQUIRE(committer.next_job().has_value());
    REQUIRE_OK(committer.note_failed_job({source}, Status(Code::kIoError, "test")));
    bench.clock.advance(expected - 1);
    CHECK_FALSE(committer.next_job().has_value());
    bench.clock.advance(1);
    expected *= 2;
  }
  for (int i = 0; i < 20; ++i) REQUIRE_OK(committer.note_failed_job({source}, Status(Code::kDamaged, "test")));
  bench.clock.advance(kLongestWaitMs - 1);
  CHECK_FALSE(committer.next_job().has_value());
  CHECK(committer.has_failed_jobs());
  committer.forget_failed_jobs();
  REQUIRE_OK(committer.publish_job(bench.build_next_job()));
  CHECK_FALSE(committer.next_job().has_value());
  CHECK(bench.number_of("r2") == 2);
}

TEST_CASE("a merge that found no space is tried again at least once in a minute") {
  Options options = manual_options();
  options.manual = false;  // only the waits need this; the bench has no threads
  Bench bench(options);
  must(bench.commit(bench.put({numbered_row("a", 1), numbered_row("b", 2)})));
  bench.flush();
  must(bench.commit(bench.remove({"a"})));
  const uint64_t source = bench.segments().at(0);
  for (int i = 0; i < 20; ++i) {
    REQUIRE_OK(bench.committer().note_failed_job({source}, Status(Code::kResourceExhausted, "test")));
  }
  CHECK_FALSE(bench.committer().next_job().has_value());
  bench.clock.advance(60'000);
  CHECK(bench.committer().next_job().has_value());
}

TEST_CASE("a damaged text stops the merge of its segment, and nothing else") {
  DocsMachine m;
  std::vector<Row> rows;
  for (int i = 1; i <= 5; ++i) rows.push_back(numbered_row("x" + std::to_string(i), i));
  must(m.db->put("docs", rows));
  must(m.db->flush());
  m.remove("x1");
  const std::string file = "db/" + m.files_like(".seg")[0];
  const Bytes bytes = *m.fs.content(file);
  const std::string text = "word4 all";
  const auto at = std::ranges::search(bytes, text).begin() - bytes.begin();
  REQUIRE(static_cast<size_t>(at) < bytes.size());
  REQUIRE(m.fs.flip_bit(file, static_cast<uint64_t>(at) * 8));
  CHECK_CODE(m.db->run_step(Step::kMergeBuild), Code::kDamaged);
  CHECK_FALSE(m.db->stats().read_only);
  CHECK_FALSE(m.db->stats().job_error.empty());
  CHECK(m.files_like(".seg").size() == 1);
  CHECK(m.db->stats().collections.at("docs").rows == 4);
  m.put("y", 1);
}
