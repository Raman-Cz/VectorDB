// Merges and rewrites, step by step in manual mode.
#include <algorithm>
#include <map>
#include <utility>

#include "engine_test_bench.h"
#include "engine_test_secret.h"

using namespace vw;
using namespace vw::test;

namespace {

void flush(Machine& m) { must(m.db->flush()); }

// Builds and publishes the next job, if there is one.
bool merge_once(Machine& m) {
  if (!possible(*m.db, Step::kMergeBuild)) return false;
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  CHECK_FALSE(possible(*m.db, Step::kMergeBuild));  // one job at a time
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  return true;
}

uint64_t segments(const Machine& m) { return m.db->stats().collections.at("docs").segments; }

// Each row in its own segment: r1, r2, ...
void put_segments(DocsMachine& m, int count, int first = 1) {
  for (int i = first; i < first + count; ++i) {
    m.put("r" + std::to_string(i), i);
    flush(m);
  }
}

// One segment with the rows <prefix>1 to <prefix>count.
void put_together(DocsMachine& m, const std::string& prefix, int count) {
  std::vector<Row> rows;
  for (int i = 1; i <= count; ++i) rows.push_back(numbered_row(prefix + std::to_string(i), i));
  must(m.db->put("docs", std::move(rows)));
  flush(m);
}

}  // namespace

TEST_CASE("the level of a segment grows with the factor 8 from 32 MiB on") {
  constexpr uint64_t kUnit = uint64_t{32} << 20;
  CHECK(level_of(0) == 0);
  CHECK(level_of(1) == 0);
  CHECK(level_of(8 * kUnit - 1) == 0);
  CHECK(level_of(8 * kUnit) == 1);
  CHECK(level_of(64 * kUnit - 1) == 1);
  CHECK(level_of(64 * kUnit) == 2);
}

TEST_CASE("eight segments of one level are merged, and seven are not") {
  DocsMachine m;
  put_segments(m, 7);
  CHECK_FALSE(merge_once(m));
  put_segments(m, 1, 8);
  const std::string before = contents(*m.db);
  REQUIRE_OK(m.db->merge());
  CHECK(merge_once(m));
  CHECK(contents(*m.db) == before);
  CHECK(segments(m) == 1);
  CHECK(m.files_like(".seg").size() == 1);
  CHECK_FALSE(merge_once(m));
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
}

TEST_CASE("a merge takes the eight smallest segments, and never makes one that is too large") {
  SUBCASE("rows") {
    Options options = manual_options();
    options.max_segment_rows = 20;
    DocsMachine m(1, options);
    put_together(m, "large", 13);
    put_segments(m, 7);
    CHECK(merge_once(m));  // 20 rows
    CHECK(segments(m) == 1);
    put_segments(m, 7, 8);
    CHECK_FALSE(merge_once(m));  // 27 rows
    put_segments(m, 1, 15);
    CHECK(merge_once(m));  // the eight small ones
    CHECK(segments(m) == 2);
  }
  SUBCASE("bytes") {
    DocsMachine m;
    put_segments(m, 7);
    const uint64_t one = m.fs.content("db/" + m.files_like(".seg")[0])->size();
    m.options.max_segment_bytes = 7 * one;
    REQUIRE_OK(m.open());
    put_segments(m, 3, 8);
    CHECK_FALSE(merge_once(m));
    m.options.max_segment_bytes = 9 * one;
    REQUIRE_OK(m.open());
    CHECK(merge_once(m));
  }
  SUBCASE("the memory budget") {
    DocsMachine m;
    put_segments(m, 9);
    const uint64_t one = m.fs.content("db/" + m.files_like(".seg")[0])->size();
    m.options.memory_budget = 5 * 7 * one;
    REQUIRE_OK(m.open());
    CHECK_FALSE(merge_once(m));
    m.options.memory_budget = 5 * 9 * one;
    REQUIRE_OK(m.open());
    CHECK(merge_once(m));
  }
}

TEST_CASE("a segment is rewritten when 20 percent of its rows are marked") {
  DocsMachine m;
  put_together(m, "x", 10);
  m.remove("x3");
  CHECK_FALSE(merge_once(m));
  m.remove("x7");
  CHECK(m.db->stats().collections.at("docs").deleted_rows == 2);
  const std::string before = contents(*m.db);
  CHECK(merge_once(m));
  CHECK(contents(*m.db) == before);
  CHECK(m.db->stats().collections.at("docs").deleted_rows == 0);
  CHECK(m.files_like(".seg").size() == 1);
}

TEST_CASE("a segment without a visible row goes away, and no new file comes") {
  DocsMachine m;
  put_together(m, "x", 3);
  must(m.db->remove("docs", {"x1", "x2", "x3"}));
  CHECK(merge_once(m));
  CHECK(segments(m) == 0);
  CHECK(m.files_like(".seg").empty());
  m.power_cut();
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().collections.at("docs").rows == 0);
}

TEST_CASE("a mark that is old enough starts a rewrite") {
  Options options = manual_options();
  options.purge_age_ms = 100'000;
  DocsMachine m(1, options);
  put_together(m, "x", 100);
  m.remove("x3");
  m.clock.advance(60'000);
  m.remove("x4");  // the oldest mark counts
  m.clock.advance(39'999);
  CHECK_FALSE(merge_once(m));
  flush(m);
  SUBCASE("in one run") {}
  SUBCASE("after an open") { REQUIRE_OK(m.open()); }
  CHECK_FALSE(merge_once(m));
  m.clock.advance(1);
  CHECK(merge_once(m));
  CHECK(m.db->stats().collections.at("docs").deleted_rows == 0);
  CHECK_FALSE(merge_once(m));
}

TEST_CASE("Q42: a wall clock that was set back makes a mark wait one more age, and not for ever") {
  Options options = manual_options();
  options.purge_age_ms = 100'000;
  DocsMachine m(1, options);
  put_together(m, "x", 100);
  m.clock.jump_wall(400'000'000);
  m.remove("x3");
  flush(m);
  m.clock.jump_wall(-400'000'000);
  SUBCASE("in one run") {}
  SUBCASE("after an open") { REQUIRE_OK(m.open()); }
  CHECK_FALSE(merge_once(m));
  m.clock.advance(99'999);
  CHECK_FALSE(merge_once(m));
  m.clock.advance(1);
  CHECK(merge_once(m));
}

TEST_CASE("marks that arrive during a merge get the time of its start") {
  Options options = manual_options();
  options.purge_age_ms = 100'000;
  DocsMachine m(1, options);
  put_together(m, "x", 100);
  m.remove("x3");
  m.clock.advance(100'000);
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  m.remove("x4");
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  CHECK(m.db->stats().collections.at("docs").deleted_rows == 1);
  CHECK_FALSE(merge_once(m));  // with the time of x3, it would run again at once
  m.clock.advance(100'000);
  CHECK(merge_once(m));
}

TEST_CASE("a dropped vector field leaves the files") {
  DocsMachine m;
  SchemaChange add;
  add.add_vector = VectorFieldSpec{"w", 1, Metric::kL2, ""};
  must(m.db->change_schema("docs", add));
  Row row = numbered_row("a", 1);
  row.vectors["w"] = {5};
  must(m.db->put("docs", {row, numbered_row("b", 1)}));
  flush(m);
  SchemaChange drop;
  drop.drop_vector = "w";
  must(m.db->change_schema("docs", drop));
  const std::string before = contents(*m.db);
  SUBCASE("the manifest has the new schema") { flush(m); }
  SUBCASE("the manifest still has the old schema, and the log has the change") {}
  CHECK(merge_once(m));
  CHECK_FALSE(merge_once(m));
  CHECK(contents(*m.db) == before);
  m.power_cut();
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
}

TEST_CASE("a field that was declared after the flush gets its index with the merge") {
  DocsMachine m;
  put_segments(m, 7);
  must(m.db->put("docs", {{"later", {}, {}, {{"n", value(1)}, {"late", value(5)}}}}));
  flush(m);
  SchemaChange add;
  add.add_field = IndexedFieldSpec{"late", filter::FieldType::kInt};
  must(m.db->change_schema("docs", add));
  const std::string before = contents(*m.db);
  CHECK(merge_once(m));
  CHECK(contents(*m.db) == before);
  m.power_cut();  // the manifest has the schema without the field, the log has the change
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
  CHECK(must(m.db->count_where("docs", equals("late", value(5)))) == 1);
}

TEST_CASE("S2: deletes and replaces that cross a merge count, also after a power cut") {
  // Each request runs before the build, between build and publish, or after the publish.
  for (int crossing = 0; crossing < 27; ++crossing) {
    CAPTURE(crossing);
    DocsMachine m;
    put_segments(m, 8);
    const auto run = [&](int moment) {
      if (crossing % 3 == moment) m.remove("r2", Durability::kOs);
      if (crossing / 3 % 3 == moment) m.put("r3", 33, Durability::kOs);
      if (crossing / 9 == moment) must(m.db->set("docs", {{"r4", {}, {}, {{"n", value(44)}}}}, Durability::kOs));
    };
    run(0);
    REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
    run(1);
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    run(2);
    CHECK(m.number_of("r2") == -1);
    CHECK(m.number_of("r3") == 33);
    CHECK(m.number_of("r4") == 44);
    must(m.db->put("docs", {numbered_row("last", 1)}));  // makes the others safe
    const std::string after = contents(*m.db);
    m.power_cut();
    REQUIRE_OK(m.open());
    CHECK(contents(*m.db) == after);
  }
}

TEST_CASE("a merge removes an old row only when the newer write is safe from a power cut") {
  DocsMachine m;
  put_segments(m, 8);
  m.put("r1", 100, Durability::kOs);
  CHECK(merge_once(m));
  CHECK(m.db->stats().durable_seq == m.db->stats().seq);
  m.power_cut();
  REQUIRE_OK(m.open());
  CHECK(m.number_of("r1") == 100);
}

TEST_CASE("a merge does not change what an older snapshot sees") {
  Bench bench;
  for (int i = 1; i <= 8; ++i) {
    must(bench.commit(bench.put("r" + std::to_string(i), i)));
    bench.flush();
  }
  const auto old = bench.view();
  must(bench.commit(bench.remove({"r1"})));
  REQUIRE_OK(bench.committer().publish_job(bench.build_next_job()));
  CHECK(bench.number_of("r1") == -1);
  const GetResult got = must(get_rows(old->snapshot, "docs", {"r1", "r2"}, kAll));
  CHECK(got.rows.size() == 2);
}

TEST_CASE("a merge is discarded when a flush has removed its sources with their collection") {
  DocsMachine m;
  put_segments(m, 8);
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  must(m.db->drop_collection("docs"));
  SUBCASE("the flush comes first") {
    flush(m);
    CHECK(m.files_like(".seg").size() == 9);  // the result, which nobody needs, and the files that the merge has read
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  }
  SUBCASE("the merge comes first, and the flush removes its result") {
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    CHECK(m.files_like(".seg").size() == 1);
    flush(m);
  }
  CHECK(m.files_like(".seg").empty());
  CHECK_FALSE(possible(*m.db, Step::kMergeBuild));
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().collections.empty());
}

TEST_CASE("a new collection with the name of a dropped one is not touched by a merge of the old one") {
  DocsMachine m;
  put_segments(m, 8);
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  must(m.db->drop_collection("docs"));
  must(m.db->create_collection(docs_spec()));
  m.put("new", 1);
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  CHECK(m.db->stats().collections.at("docs").rows == 1);
  CHECK(segments(m) == 0);
  flush(m);
  REQUIRE_OK(m.open());
  CHECK(m.number_of("new") == 1);
  CHECK(m.number_of("r1") == -1);
}

TEST_CASE("only one of two results for the same segment is published") {
  Bench bench;
  std::vector<Row> rows;
  for (int i = 1; i <= 5; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(bench.commit(bench.put(rows)));
  bench.flush();
  must(bench.commit(bench.remove({"r1"})));
  RewriteResult first = bench.build_next_job();
  RewriteResult second = bench.build_next_job();  // two jobs at once: the queue never does this
  const uint64_t kept = first.segment->entry.number;
  const uint64_t gone = second.segment->entry.number;
  REQUIRE_OK(bench.committer().publish_job(std::move(first)));
  must(bench.commit(bench.remove({"r2"})));
  REQUIRE_OK(bench.committer().publish_job(std::move(second)));
  CHECK(bench.segments() == std::vector<uint64_t>{kept});
  CHECK_FALSE(bench.in_folder(gone));
  CHECK(bench.number_of("r2") == -1);
  CHECK(bench.number_of("r3") == 3);
}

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

TEST_CASE("a damaged text stops the merge of its segment, and nothing else") {
  DocsMachine m;
  put_together(m, "x", 5);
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
