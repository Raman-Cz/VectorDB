// "Deleted means gone" also counts if the memory budget is full: a purge goes above the limit, and any
// other merge waits.
#include <algorithm>
#include <utility>

#include "engine_test_bench.h"
#include "engine_test_secret.h"

using namespace vw;
using namespace vw::test;

namespace {

// A segment with the secret row, and one with rows of its own. Both have a mark after remove_two().
void put_two_segments(Bench& bench) {
  for (const std::string name : {"a", "b"}) {
    std::vector<Row> rows = {name == "a" ? secret_row() : numbered_row("gone", 1)};
    for (int i = 0; i < 9; ++i) rows.push_back(numbered_row(name + std::to_string(i), i));
    must(bench.commit(bench.put(rows)));
    bench.flush();
  }
}
void remove_two(Bench& bench) {
  must(bench.commit(bench.remove({"secretid", "gone"})));
  bench.flush();
}

}  // namespace

TEST_CASE("a purge ends in a database that refuses every put, because vectors fill 64 MiB") {
  Options options = manual_options();
  options.memory_budget = uint64_t{64} << 20;
  DocsMachine m(1, options);
  CollectionSpec spec = docs_spec("large");
  spec.vectors[0].dim = 4096;
  must(m.db->create_collection(spec));
  Status put;
  int count = 0;
  for (; put.ok(); count += 50) put = m.db->put("large", large_rows(count, 50, 4096)).status();
  CHECK_CODE(put, Code::kResourceExhausted);
  must(m.db->flush());
  must(m.db->remove("large", {large_id(1007)}));
  CHECK(files_with(m.fs, bytes_of(large_id(1007))).size() == 2);  // a segment and the log

  uint64_t most_used = 0;
  const uint64_t target = must(m.db->purge());
  run_purge(m, target, [&] { most_used = std::max(most_used, m.db->stats().memory_used); });
  CHECK(m.db->stats().purged_seq == target);
  CHECK(m.db->stats().job_error.empty());
  CHECK(files_with(m.fs, bytes_of(large_id(1007))).empty());
  CHECK(m.db->stats().collections.at("large").rows == static_cast<uint64_t>(count - 50 - 1));
  CHECK(most_used > options.memory_budget);  // the stats hide nothing
  CHECK(m.db->stats().memory_used < options.memory_budget);
}

TEST_CASE("a purge in a full budget rewrites every segment beside an old search, and ends after it") {
  Bench bench;
  put_two_segments(bench);
  std::shared_ptr<const Published> search = bench.view();  // keeps the old segments in memory
  remove_two(bench);
  const Reservation others = bench.shared.budget->force(bench.shared.budget->limit());
  Committer& committer = bench.committer();
  committer.ask_purge(bench.view()->snapshot.seq);
  for (int part = 0; part < 2; ++part) REQUIRE_OK(committer.publish_job(bench.build_next_job()));
  CHECK_FALSE(committer.next_job().has_value());
  REQUIRE_OK(committer.run_purge_step());  // started
  CHECK_FALSE(committer.purge_can_go_on());
  CHECK(must(get_rows(search->snapshot, "docs", {"secretid"}, kAll)).rows.size() == 1);
  search.reset();
  REQUIRE(committer.purge_can_go_on());
  REQUIRE_OK(committer.run_purge_step());
  CHECK_FALSE(committer.has_purge());
  check_gone(bench.fs);
}

TEST_CASE("a rewrite that the purge age asks for does not wait for the budget, and one for 20% marks does") {
  Options options = manual_options();
  Bench bench(options);
  put_two_segments(bench);
  const Reservation others = bench.shared.budget->force(bench.shared.budget->limit());
  must(bench.commit(bench.remove({"b1", "b2", "b3"})));
  const Rewrite many_marks = bench.next_rewrite();
  CHECK_FALSE(many_marks.must_go);
  CHECK_CODE(build_rewrite(bench.shared, many_marks).status(), Code::kResourceExhausted);

  must(bench.commit(bench.remove({"secretid"})));
  bench.clock.advance(options.purge_age_ms);
  bench.flush();
  for (int part = 0; part < 2; ++part) {
    CHECK(bench.next_rewrite().must_go);
    REQUIRE_OK(bench.committer().publish_job(bench.build_next_job()));
  }
  CHECK_FALSE(bench.committer().next_job().has_value());
  CHECK(files_with(bench.fs, secrets().at("text")).empty());
}
