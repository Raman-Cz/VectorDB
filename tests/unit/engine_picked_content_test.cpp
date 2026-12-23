// The content of a new segment, and the memory that a flush and a merge reserve for it.
#include <algorithm>

#include "engine/picked_content.h"
#include "engine_test_bench.h"
#include "engine_test_content.h"
#include "engine_test_world.h"
#include "store/container.h"

using namespace vw;
using namespace vw::test;

namespace {

using Sections = std::map<std::string, Bytes>;

// Every section of a segment file by its name. Their order in the file means nothing to a reader.
Sections sections_of(Fs& fs, const store::Id16& database_id, uint64_t number) {
  auto file = must(fs.open_read("db/" + store::file_name(store::FileKind::kSegment, number)));
  const store::FileIdentity identity = {store::FileKind::kSegment, database_id, number};
  const auto reader = must(store::ContainerReader::open(std::move(file), identity));
  Sections sections;
  for (const std::string& name : reader.names()) sections[name] = must(reader.read(name));
  return sections;
}

// The sections that write_segment makes from the same rows when all of them are in memory.
Sections written_at_once(Bench& bench, const std::vector<Pick>& picks, uint64_t number) {
  SimFs other(1);
  REQUIRE_OK(other.create_folder("db"));
  ThreadPool pool(0);
  const store::SegmentContent content = must(build_content(*bench.schema(), picks, kKey, pool));
  must(store::write_segment(other, "db", bench.shared.database_id, number, kKey, content));
  return sections_of(other, bench.shared.database_id, number);
}

Pick all_rows(const RowSource& source) {
  Pick pick{&source, {}};
  for (uint32_t row = 0; row < source.row_count(); ++row) pick.rows.push_back(row);
  return pick;
}

// What is in use while a file is written, above the use now.
uint64_t most_reserved(Bench& bench, const std::function<void()>& work) {
  const uint64_t before = bench.shared.budget->used();
  uint64_t most = before;
  bench.watched.watch([&] { most = std::max(most, bench.shared.budget->used()); });
  work();
  bench.watched.watch({});
  return most - before;
}

}  // namespace

TEST_CASE("a flush and a merge write the same sections as a segment that is made in memory") {
  Bench bench;
  std::vector<std::shared_ptr<const Published>> old;  // keeps the sources open
  for (int segment = 0; segment < 8; ++segment) {
    std::vector<Row> rows;
    for (int i = 0; i < 30; ++i) {
      Row row = numbered_row("r" + std::to_string(segment) + "/" + std::to_string(i), i);
      if (i % 3 == 0) row.vectors.clear();
      if (i % 4 == 0) row.texts.clear();
      if (i % 5 == 0) row.metadata.clear();
      rows.push_back(row);
    }
    must(bench.commit(bench.put(rows)));
    bench.flush();
    const uint64_t number = bench.segments().back();
    const auto source = bench.view()->snapshot.collections.at("docs")->sources.back();
    CHECK(sections_of(bench.fs, bench.shared.database_id, number) == written_at_once(bench, {all_rows(*source)}, number));
  }
  must(bench.commit(bench.remove({"r0/1", "r3/3", "r7/29"})));
  const Rewrite work = bench.next_rewrite();
  REQUIRE(work.sources.size() == 8);
  const RewriteResult merged = must(build_rewrite(bench.shared, work));
  std::vector<Pick> picks;
  for (size_t i = 0; i < work.sources.size(); ++i) picks.push_back({work.sources[i].file.get(), merged.rows[i]});
  const uint64_t number = merged.segment->entry.number;
  CHECK(merged.segment->entry.row_count == 237);
  CHECK(sections_of(bench.fs, bench.shared.database_id, number) == written_at_once(bench, picks, number));
}

TEST_CASE("a long section comes in pieces, so it never is in memory as a whole") {
  store::Schema schema = test_schema();
  Memtable table(kKey);
  set_metrics(table, schema);
  Pick pick{&table, {}};
  for (int i = 0; i < 20'000; ++i) {
    const std::string number = std::to_string(1'000'000 + i);
    pick.rows.push_back(table.add(prepared({"r" + number, {}, {{3, "a" + number + " b" + number}}, {{"tenant", value("t" + number)}}}), 1));
  }
  ThreadPool pool(0);
  const std::vector<Pick> picks = {pick};
  PickedContent content(schema, picks, pool);
  REQUIRE_OK(content.prepare());
  for (const std::string& name : {sections::words(3), sections::index(5)}) {
    CAPTURE(name);
    size_t total = 0;
    size_t longest = 0;
    REQUIRE_OK(content.write_extra(name, [&](ByteSpan piece) -> Status {
      total += piece.size();
      longest = std::max(longest, piece.size());
      return {};
    }));
    CHECK(total > 6 * store::kChunkSize);
    CHECK(longest < 2 * store::kChunkSize);
  }
}

TEST_CASE("a flush tells the budget what it needs, also if that is more than the budget has") {
  Bench bench;
  std::vector<Row> rows;
  for (int i = 0; i < 100; ++i) {
    rows.push_back(numbered_row("r" + std::to_string(i), i));
    rows.back().metadata["m"] = value(std::string(1000, 'm'));
  }
  must(bench.commit(bench.put(rows)));
  bench.seal();
  const Reservation others = bench.shared.budget->force(bench.shared.budget->limit());
  // At the first write there is no new segment yet, so this is the work of the flush alone.
  const uint64_t before = bench.shared.budget->used();
  std::optional<uint64_t> at_first_write;
  bench.watched.watch([&] { at_first_write = at_first_write.value_or(bench.shared.budget->used() - before); });
  const FlushResult built = must(build_flush(bench.shared, bench.committer().oldest_sealed()));
  bench.watched.watch({});
  const uint64_t new_segment = built.parts.at(0).segment.file->memory_bytes();
  CHECK(new_segment > 100'000);
  CHECK(at_first_write.value_or(0) >= new_segment);
  CHECK(at_first_write.value_or(0) < 4 * new_segment);
  CHECK(bench.shared.budget->used() - before == new_segment);  // the work gave its share back
}

TEST_CASE("a merge reserves for the rows that stay, not for the marked ones") {
  Bench bench;
  std::vector<Row> rows;
  std::vector<std::string> gone;
  for (int i = 0; i < 100; ++i) {
    rows.push_back(numbered_row("r" + std::to_string(i), i));
    rows.back().metadata["m"] = value(std::string(1000, 'm'));
    if (i % 10 != 0) gone.push_back(rows.back().id);
  }
  must(bench.commit(bench.put(rows)));
  bench.flush();
  const uint64_t old_segment = bench.view()->snapshot.collections.at("docs")->sources.back()->memory_bytes();
  must(bench.commit(bench.remove(gone)));
  uint64_t new_segment = 0;
  const uint64_t reserved = most_reserved(bench, [&] { new_segment = bench.build_next_job().segment->file->memory_bytes(); });
  CHECK(reserved >= new_segment);
  CHECK(reserved < old_segment / 2);
}

TEST_CASE("a rewrite that leaves no row needs no memory, so it also runs when all memory is used") {
  Bench bench;
  must(bench.commit(bench.put("a", 1)));
  bench.flush();
  must(bench.commit(bench.remove({"a"})));
  const Reservation others = bench.shared.budget->force(bench.shared.budget->limit());
  RewriteResult result = bench.build_next_job();
  CHECK_FALSE(result.segment.has_value());
  REQUIRE_OK(bench.committer().publish_job(std::move(result)));
  CHECK(bench.segments().empty());
}

TEST_CASE("a merge that needs more memory than writers keep free is not chosen") {
  // The rows are small in the file, and their ids need more than twice of that in memory.
  Options options = manual_options();
  options.memory_budget = 0;
  for (int round = 0; round < 2; ++round) {
    Bench bench(round == 0 ? manual_options() : options);
    for (int segment = 0; segment < 8; ++segment) {
      std::vector<Row> rows;
      for (int i = 0; i < 200; ++i) rows.push_back({std::to_string(segment) + "/" + std::to_string(i), {}, {}, {}});
      must(bench.commit(bench.put(rows)));
      bench.flush();
    }
    if (round == 1) {
      CHECK_FALSE(bench.committer().next_job().has_value());
      continue;
    }
    // The next round gets a budget that has room for the file of this merge, but not for its memory.
    const Rewrite work = bench.next_rewrite();
    uint64_t memory = 0;
    for (const LiveSegment& source : work.sources) memory += build_memory(*source.file, 200, *work.schema);
    REQUIRE(live_bytes(work) < memory);
    options.memory_budget = (live_bytes(work) + memory) / 2 * 5;
  }
}
