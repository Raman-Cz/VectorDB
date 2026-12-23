// Ids that are visible twice in one collection: a lost mark of a replaced row, with right checksums.
#include <algorithm>

#include "engine/double_ids.h"
#include "engine_test_full.h"
#include "engine_test_salvage.h"
#include "engine_test_world.h"

namespace vw::test {
namespace {

using Lines = std::vector<std::string>;

bool has(const Lines& lines, const std::string& text) {
  return std::ranges::any_of(lines, [&](const std::string& line) { return line.find(text) != std::string::npos; });
}
uint64_t good_hash(std::string_view id) { return siphash(as_bytes(id), kKey); }
uint64_t same_hash(std::string_view) { return 7; }

uint32_t add(Memtable& table, const std::string& id, uint64_t seq) { return table.add(prepared({id, {}, {}, {}}), seq); }

// Removes the mark of this row from the manifest, and writes a manifest with a right checksum.
// Returns the name of the segment.
std::string lose_mark(Machine& m, const std::string& id) {
  store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  for (store::SegmentEntry& entry : manifest.segments) {
    const store::Schema& schema = *std::ranges::find(manifest.schemas, entry.collection, &store::Schema::collection);
    const auto segment = must(Segment::open(m.fs, "db", manifest.database_id, entry, schema, kKey));
    const auto mark = std::ranges::find_if(entry.marks, [&](uint32_t row) { return segment->id(row) == id; });
    if (mark == entry.marks.end()) continue;
    entry.marks.erase(mark);
    if (entry.marks.empty()) entry.oldest_mark_ms = 0;
    ++manifest.generation;
    REQUIRE_OK(store::publish_manifest(m.fs, "db", manifest));
    return store::file_name(store::FileKind::kSegment, entry.number);
  }
  FAIL("no segment has a mark for this row");
  return "";
}

CheckReport check_closed(Machine& m, uint64_t budget = Options().memory_budget) {
  const auto before = m.disk();
  const uint64_t operations = m.fs.operations();
  const CheckReport report = must(check_folder(m.env, "db", budget));
  CHECK(m.fs.operations() == operations);
  CHECK(m.disk() == before);
  return report;
}

}  // namespace

TEST_CASE("an id that is visible in two sources is found, and equal hashes alone are no fault") {
  Memtable older(kKey);
  Memtable newer(kKey);
  for (int i = 0; i < 50; ++i) add(older, "old " + std::to_string(i), 1);
  const uint32_t replaced = add(older, "x", 2);
  add(newer, "x", 3);
  add(newer, "y", 4);
  MemoryBudget budget(1 << 20);
  for (const IdHash& hash : {IdHash(good_hash), IdHash(same_hash)}) {
    const Lines lines = must(find_double_ids({"docs", {&newer, &older}, 4}, hash, budget, 0));
    REQUIRE(lines.size() == 1);
    CHECK_MESSAGE(has(lines, "the row x of the collection docs is visible 2 times, in the logs. "), lines[0]);
    CHECK(must(find_double_ids({"docs", {&newer, &older}, 2}, hash, budget, 0)).empty());  // before the second one
  }
  older.mark(replaced, 3);
  for (const IdHash& hash : {IdHash(good_hash), IdHash(same_hash)}) {
    CHECK(must(find_double_ids({"docs", {&newer, &older}, 4}, hash, budget, 0)).empty());
  }
  CHECK(budget.used() == 0);
}

TEST_CASE("many ids are visible twice: 20 have a line, and one line counts the others") {
  Memtable older(kKey);
  Memtable newer(kKey);
  for (int i = 0; i < 500; ++i) {
    add(older, "r" + std::to_string(i), 1);
    add(newer, "r" + std::to_string(i), 2);
  }
  MemoryBudget budget(1 << 20);
  const Lines lines = must(find_double_ids({"docs", {&newer, &older}, 2}, good_hash, budget, 0));
  REQUIRE(lines.size() == 21);
  CHECK_MESSAGE(has(lines, "480 more ids of the collection docs are visible more than once"), lines.back());
}

TEST_CASE("the search takes 8 bytes for each visible row from the budget, or it does not start") {
  Memtable table(kKey);
  for (int i = 0; i < 10; ++i) add(table, "r" + std::to_string(i), 1);
  MemoryBudget exact(80);
  CHECK(must(find_double_ids({"docs", {&table}, 1}, good_hash, exact, 0)).empty());
  CHECK_CODE(find_double_ids({"docs", {&table}, 1}, good_hash, exact, 1).status(), Code::kResourceExhausted);
  MemoryBudget small(79);
  CHECK_CODE(find_double_ids({"docs", {&table}, 1}, good_hash, small, 0).status(), Code::kResourceExhausted);
}

TEST_CASE("a lost mark of a replaced row: both checks find it, although every checksum is right") {
  for (const std::string id : {"row 1", "row 2"}) {  // the log replaces "row 1" once more
    CAPTURE(id);
    SalvageMachine m;
    m.fill();
    m.close();
    CHECK(check_closed(m).ok());
    const std::string segment = lose_mark(m, id);
    const CheckReport report = check_closed(m);
    CHECK(report.open_error.empty());
    REQUIRE(report.problems.size() == 1);
    CHECK_MESSAGE(report.problems[0].starts_with("MANIFEST: the row " + id + " of the collection docs is visible 2 times, in " + segment + " and "),
                  report.problems[0]);
    REQUIRE_OK(m.open());
    const uint64_t operations = m.fs.operations();
    const Status status = m.db->check();
    CHECK_CODE(status, Code::kDamaged);
    CHECK_MESSAGE(status.message().find("the row " + id + " of the collection docs is visible 2 times") != std::string::npos, status.to_string());
    CHECK(m.fs.operations() == operations);
    // A put marks only one of the two rows. The other one is still there, next to the new row.
    m.write({{id, 9000}});
    const Status later = m.db->check();
    CHECK_CODE(later, Code::kDamaged);
    CHECK_MESSAGE(later.message().find(".seg and the logs. ") != std::string::npos, later.to_string());
  }
}

TEST_CASE("a delete in the log hides one of the two rows: the check of the folder still finds them") {
  SalvageMachine m;
  m.write({{"x", 1}, {"other", 2}});
  must(m.db->flush());
  m.write({{"x", 3}});
  must(m.db->flush());
  m.erase({"x"});
  m.close();
  CHECK(check_closed(m).ok());
  lose_mark(m, "x");
  const CheckReport report = check_closed(m);
  REQUIRE(report.problems.size() == 1);
  CHECK_MESSAGE(has(report.problems, "the row x of the collection docs is visible 2 times"), report.problems[0]);
}

TEST_CASE("no room in the memory budget: the folder gets a note, the open database an error, and a backup works") {
  SalvageMachine m;
  m.fill();
  for (int i = 0; i < 500; ++i) m.write({{"small " + std::to_string(i), i}});
  m.close();
  const CheckReport report = check_closed(m, 1000);
  CHECK(report.ok());
  CHECK(has(report.notes, "The search for ids that are visible more than once is not complete: "));
  CHECK_FALSE(has(check_closed(m).notes, "The search for ids"));
  m.options.memory_budget = kSmallestBudget;  // the rows are more than that, and an open takes them anyway
  REQUIRE_OK(m.open());
  REQUIRE(m.db->stats().memory_used > kSmallestBudget);
  const Status status = m.db->check();
  CHECK_CODE(status, Code::kResourceExhausted);
  CHECK_MESSAGE(status.message().find("every file is good, but the search for ids that are visible twice was left out") != std::string::npos, status.to_string());
  REQUIRE_OK(m.db->backup("copy"));
}

TEST_CASE("an open refuses the folder: a note says that the search for double ids is not complete") {
  SalvageMachine m;
  m.fill();
  m.close();
  const std::string segment = lose_mark(m, "row 1");
  REQUIRE(m.fs.flip_bit("db/" + segment, 8 * (kBlockSize + 20)));
  const CheckReport report = check_closed(m);
  CHECK_FALSE(report.open_error.empty());
  CHECK(has(report.problems, segment));
  CHECK(has(report.notes, "is not complete: an open refuses the folder"));
}

}  // namespace vw::test
