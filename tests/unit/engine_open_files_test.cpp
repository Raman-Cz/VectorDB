// A process may have only a few hundred files open, and a database can have thousands of segments.
// So a segment opens its file for each use, and the file stays in the folder as long as somebody can
// still use it (docs/DESIGN.md sections 6 and 9, D33).
#include <algorithm>
#include <atomic>
#include <numeric>
#include <random>

#include "engine_test_bench.h"
#include "engine_test_counting_fs.h"
#include "engine_test_gate.h"
#include "engine_test_threaded.h"
#include "engine_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

// Text field 3 has texts of every size around a chunk (65,536 bytes), and rows without a text.
// Text field 4 has a short text in each row.
std::vector<TestRow> rows_with_texts() {
  std::vector<TestRow> rows;
  const std::vector<size_t> sizes = {0, 1, 65'535, 0, 65'536, 65'537, 200'000, 3, 0, 70'000, 5};
  for (size_t i = 0; i < 40; ++i) {
    TestRow row;
    row.id = "r" + std::to_string(100 + i);
    if (i % 4 != 3) row.texts[3] = std::string(sizes[i % sizes.size()], static_cast<char>('a' + i % 26));
    row.texts[4] = "title " + std::to_string(i);
    rows.push_back(row);
  }
  return rows;
}

std::string text_in(const Result<std::optional<std::string>>& text) { return must(text).value_or("none"); }

}  // namespace

TEST_CASE("a database with 300 segments and graphs works with 8 open files") {
  SimFs disk(1);
  CountingFs fs(disk, 8);
  SimClock clock;
  SimRandom random(1);
  Env env{fs, clock, random};
  Options options = manual_options();
  options.graph_min_rows = 2;
  auto db = must(Database::open(env, "db", options));
  const int collections = 300;
  const auto name = [](int i) { return "c" + std::to_string(i); };
  for (int i = 0; i < collections; ++i) {
    must(db->create_collection(docs_spec(name(i))));
    must(db->put(name(i), {numbered_row("a", i), numbered_row("b", i + 1)}));
  }
  REQUIRE_OK(db->flush().status());
  for (int graphs = 0; graphs < 20; ++graphs) {
    REQUIRE_OK(db->run_step(Step::kMergeBuild));
    REQUIRE_OK(db->run_step(Step::kMergePublish));
  }
  CHECK(db->stats().collections.at(name(0)).graphs == 1);
  const int with_segments = fs.open_files();
  CHECK(with_segments <= 2);  // the log, and at most one more
  REQUIRE_OK(db->close());
  db.reset();
  CHECK(fs.open_files() == 0);

  db = must(Database::open(env, "db", options));
  CHECK(fs.open_files() == with_segments);
  for (int i = 0; i < collections; ++i) {
    SearchRequest request;
    request.text = "word" + std::to_string(i);
    request.include = kAll;
    const SearchResponse found = must(db->search(name(i), request));
    REQUIRE(found.hits.size() == 1);
    CHECK(describe(found.hits[0].row) == describe(numbered_row("a", i)));
  }
  REQUIRE_OK(db->check());
  REQUIRE_OK(db->backup("copy"));
  CHECK(fs.open_files() == with_segments);
  CHECK(fs.most_open_files() < 8);
}

TEST_CASE("an old snapshot reads the text of a segment that a merge has replaced") {
  Bench bench;
  must(bench.commit(bench.put({numbered_row("a", 1), numbered_row("b", 2)})));
  bench.flush();
  const uint64_t old_file = bench.segments().at(0);
  auto old = bench.view();
  must(bench.commit(bench.remove({"a"})));
  REQUIRE_OK(bench.committer().publish_job(bench.build_next_job()));
  REQUIRE(bench.segments().at(0) != old_file);

  // The search still has a use for the file, so nobody deletes it.
  CHECK(bench.in_folder(old_file));
  CHECK(bench.shared.unused.size() == 1);
  bench.clock.advance(kRetryAfterMs);
  CHECK_FALSE(bench.committer().can_delete_files());
  REQUIRE_OK(bench.committer().delete_files());
  CHECK(bench.in_folder(old_file));
  const GetResult got = must(get_rows(old->snapshot, "docs", {"a"}, kAll));
  REQUIRE(got.rows.size() == 1);
  CHECK(describe(got.rows[0]) == describe(numbered_row("a", 1)));

  old.reset();
  bench.clock.advance(kRetryAfterMs);
  REQUIRE(bench.committer().can_delete_files());
  REQUIRE_OK(bench.committer().run_timers());
  CHECK_FALSE(bench.in_folder(old_file));
  CHECK(bench.shared.unused.empty());
  CHECK(bench.number_of("b") == 2);
}

TEST_CASE("without an old snapshot the file of a replaced segment goes at once") {
  Bench bench;
  must(bench.commit(bench.put({numbered_row("a", 1), numbered_row("b", 2)})));
  bench.flush();
  const uint64_t old_file = bench.segments().at(0);
  must(bench.commit(bench.remove({"a"})));
  REQUIRE_OK(bench.committer().publish_job(bench.build_next_job()));
  CHECK_FALSE(bench.in_folder(old_file));
  CHECK(bench.shared.unused.empty());
}

TEST_CASE("a text whose file cannot be opened now is an error of that call alone") {
  GateMachine m;
  must(m.db->put("docs", {numbered_row("a", 1)}));
  must(m.db->flush());
  int opened = 0;
  m.fs.set([&](const std::string& what, const std::string&) {
    if (what != "open_read") return Status();
    ++opened;
    return Status(Code::kIoError, "too many open files");
  });
  CHECK_CODE(m.db->get("docs", {"a"}, kAll).status(), Code::kIoError);
  CHECK(opened == 1);
  const Include no_texts = {.vectors = true, .texts = false, .metadata = true};
  CHECK(must(m.db->get("docs", {"a"}, no_texts)).rows.size() == 1);  // needs no file
  CHECK(opened == 1);
  CHECK_FALSE(m.db->stats().read_only);
  m.fs.open_all();
  CHECK(must(m.db->get("docs", {"a"}, kAll)).rows.at(0).texts.at("body") == "word1 all");
  must(m.db->put("docs", {numbered_row("b", 2)}));
}

TEST_CASE("a text whose file is gone is damage with the name of the file, and never a wrong text") {
  World world(test_schema());
  world.put(rows_with_texts());
  world.flush();
  Segment& segment = world.segment(0);
  const std::string path = "db/" + store::file_name(store::FileKind::kSegment, segment.number());
  REQUIRE_OK(world.fs().remove(path));
  for (const Status& status : {segment.text(3, 1).status(), segment.open_texts().status(), segment.check_all(world.schema())}) {
    CHECK_CODE(status, Code::kDamaged);
    CHECK_MESSAGE(status.message().find(path) != std::string::npos, status.message());
  }
  // Another file with the same name. Its bytes do not fit the checksums that the open has read.
  Memtable other(kKey);
  auto rows = rows_with_texts();
  rows[1].texts[3] = "z";
  for (const TestRow& row : rows) other.add(prepared(row), 1);
  ThreadPool pool(0);
  std::vector<uint32_t> all(rows.size());
  std::iota(all.begin(), all.end(), 0U);
  write_content(world.fs(), segment.number(), 5, must(build_content(world.schema(), {{&other, all}}, kKey, pool)));
  CHECK_CODE(segment.text(3, 1).status(), Code::kDamaged);
}

TEST_CASE("a reader for many texts gives the same texts in any order, and it reads each part of the file once") {
  World world(test_schema());
  world.put(rows_with_texts());
  world.flush();
  CountingFs fs(world.fs());
  const Segment& first = world.segment(0);
  store::SegmentEntry entry;
  entry.number = first.number();
  entry.row_count = first.row_count();
  entry.bytes = first.file_bytes();
  const auto segment = must(Segment::open(fs, "db", kDatabase, entry, world.schema(), kKey));
  CHECK(fs.open_files() == 0);

  std::vector<std::pair<uint32_t, uint32_t>> places;
  for (const uint32_t field : {3U, 4U, 99U}) {
    for (uint32_t row = 0; row < segment->row_count(); ++row) places.emplace_back(field, row);
  }
  const auto reader = must(segment->open_texts());
  CHECK(fs.open_files() == 1);
  const int before = fs.reads();
  for (const auto& [field, row] : places) {
    const std::string text = text_in(segment->text(field, row));
    const std::string same = text_in(reader->text(field, row));
    CHECK(text.size() == same.size());
    CHECK(text == same);
  }
  CHECK(fs.open_files() == 1);
  CHECK(fs.reads() > before);

  std::mt19937 random(1);
  std::shuffle(places.begin(), places.end(), random);
  for (const auto& [field, row] : places) CHECK(text_in(reader->text(field, row)) == text_in(segment->text(field, row)));

  const auto in_order = must(segment->open_texts());
  const int start = fs.reads();
  for (uint32_t row = 0; row < segment->row_count(); ++row) must(in_order->text(4, row));
  CHECK(fs.reads() - start <= 2);  // 40 short texts lie in one or two parts of 64 KiB
}

TEST_CASE("readers get every text while merges replace the files under them") {
  Options options = threaded(20'000);
  Threaded m(options);
  const int count = 40;
  const std::string filler(400, 'x');
  const auto row = [&](int i, int round) {
    return Row{"r" + std::to_string(i), {}, {{"body", filler + std::to_string(i)}}, {{"n", value(round)}}};
  };
  std::vector<Row> rows;
  std::vector<std::string> ids;
  for (int i = 0; i < count; ++i) {
    rows.push_back(row(i, 0));
    ids.push_back(rows.back().id);
  }
  must(m.db->put("docs", rows));
  std::atomic<bool> stop{false};
  std::atomic<int> wrong{0};
  std::atomic<int> reads{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 3; ++t) {
    readers.emplace_back([&] {
      while (!stop) {
        const auto got = m.db->get("docs", ids, kAll);
        bool right = got.ok() && got->rows.size() == ids.size();
        for (size_t i = 0; right && i < ids.size(); ++i) right = got->rows[i].texts.at("body") == filler + std::to_string(i);
        if (!right) ++wrong;
        ++reads;
      }
    });
  }
  for (int round = 1; round <= 60; ++round) {
    for (Row& one : rows) one.metadata["n"] = value(round);
    must(m.db->put("docs", rows));
    if (round % 5 == 0) must(m.db->flush());
  }
  CHECK(becomes_true([&] { return reads > 50; }));
  stop = true;
  for (std::thread& reader : readers) reader.join();
  CHECK(wrong == 0);
  CHECK(m.segments_made() > 10);
  CHECK(becomes_true([&] { return m.db->stats().old_files == 0; }));
}
