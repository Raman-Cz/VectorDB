#include <algorithm>

#include "engine_test_random.h"

using namespace vw;
using namespace vw::test;

namespace {

// A small disk, and the usual way from rows to an open segment.
struct Disk {
  SimFs fs{1};
  ThreadPool pool{2};
  uint64_t next = 1;
  store::SegmentEntry entry;  // of the last segment

  Disk() { REQUIRE_OK(fs.create_folder("db")); }
  std::shared_ptr<Segment> segment(const store::Schema& schema, const std::vector<Pick>& picks) {
    entry = write_content(fs, next++, schema.collection, must(build_content(schema, picks, kKey, pool)));
    return must(Segment::open(fs, "db", kDatabase, entry, schema, kKey));
  }
};

std::vector<uint32_t> all_rows(const RowSource& source) {
  std::vector<uint32_t> rows(source.row_count());
  for (uint32_t row = 0; row < rows.size(); ++row) rows[row] = row;
  return rows;
}

std::unique_ptr<Memtable> table_of(const store::Schema& schema, const std::vector<TestRow>& rows) {
  auto table = std::make_unique<Memtable>(kKey);
  set_metrics(*table, schema);
  for (const TestRow& row : rows) table->add(prepared(row), 1);
  return table;
}

std::vector<TestRow> random_rows(Chooser& choose, const store::Schema& schema, uint32_t count, const std::string& prefix) {
  std::vector<TestRow> rows;
  for (uint32_t i = 0; i < count; ++i) rows.push_back(random_row(choose, schema, prefix + std::to_string(i)));
  return rows;
}

// Every part of `segment` equals the rows, in this order.
void check_same_rows(const store::Schema& schema, const Segment& segment, const std::vector<TestRow>& rows) {
  REQUIRE(segment.row_count() == rows.size());
  std::map<uint32_t, uint32_t> vectors;
  for (uint32_t i = 0; i < rows.size(); ++i) {
    REQUIRE(segment.id(i) == rows[i].id);
    REQUIRE(segment.find(rows[i].id, 1) == i);
    REQUIRE(std::ranges::equal(segment.metadata(i), prepared(rows[i]).stored.metadata));
    for (const auto& field : schema.vectors) {
      const auto wanted = rows[i].vectors.find(field.id);
      const std::vector<float> none;
      REQUIRE(std::ranges::equal(segment.vector(field.id, i), wanted == rows[i].vectors.end() ? none : wanted->second));
      REQUIRE(segment.with_vector(field.id, segment.row_count()).test(i) == (wanted != rows[i].vectors.end()));
    }
    for (const auto& field : schema.texts) {
      const auto wanted = rows[i].texts.find(field.id);
      const auto text = must(segment.text(field.id, i));
      REQUIRE(segment.has_text(field.id, i) == (wanted != rows[i].texts.end()));
      REQUIRE(text.has_value() == (wanted != rows[i].texts.end()));
      if (text) {
        REQUIRE(*text == wanted->second);
        REQUIRE(segment.text_source(field.id)->length_of(i) == plain_words(*text).size());
      }
    }
  }
}

}  // namespace

TEST_CASE("a segment holds exactly the picked rows, in the order of the picks, also after two merges") {
  const uint64_t first = seed_or(1);
  for (uint64_t seed = first; seed < first + 8; ++seed) {
    CAPTURE(seed);
    Chooser choose(seed);
    const store::Schema schema = test_schema();
    Disk disk;
    // Four sources of different sizes, one of them empty, then two merges, then one of both.
    std::vector<std::shared_ptr<const RowSource>> sources;
    std::vector<std::vector<TestRow>> rows;
    for (const char* prefix : {"a", "b", "c", "d"}) {
      rows.push_back(random_rows(choose, schema, choose.one_in(4) ? 0 : 1 + choose.below(150), prefix));
      sources.push_back(table_of(schema, rows.back()));
    }
    while (sources.size() > 1) {
      std::vector<std::shared_ptr<const RowSource>> next;
      std::vector<std::vector<TestRow>> next_rows;
      for (size_t i = 0; i < sources.size(); i += 2) {
        std::vector<Pick> picks;
        next_rows.emplace_back();
        for (const size_t j : {i + 1, i}) {
          picks.push_back({sources[j].get(), {}});
          for (uint32_t row = sources[j]->row_count(); row-- > 0;) {
            if (choose.one_in(5)) continue;
            picks.back().rows.push_back(row);
            next_rows.back().push_back(rows[j][row]);
          }
        }
        const auto segment = disk.segment(schema, picks);
        check_same_rows(schema, *segment, next_rows.back());
        REQUIRE_OK(segment->check_all(schema));
        CHECK_FALSE(segment->has_dropped_field(schema));
        next.push_back(segment);
      }
      sources = next;
      rows = next_rows;
    }
  }
}

TEST_CASE("the marks of a segment hide a row from its seq on, and marks of the manifest hide it for all") {
  const store::Schema schema = test_schema();
  Disk disk;
  Chooser choose(1);
  const auto table = table_of(schema, random_rows(choose, schema, 200, "r"));
  const auto segment = disk.segment(schema, {{table.get(), all_rows(*table)}});
  CHECK(segment->visible_rows(5, 200).count() == 200);
  CHECK(segment->marked_rows().empty());
  segment->mark(70, 10);
  segment->mark(3, 20);
  CHECK(segment->marked_rows() == std::vector<uint32_t>{3, 70});
  CHECK(segment->marked_count() == 2);
  CHECK(segment->deleted_seq(70) == 10);
  CHECK(segment->deleted_seq(71) == kNeverDeleted);
  for (const auto& [seq, count] : std::vector<std::pair<uint64_t, uint32_t>>{{9, 200}, {10, 199}, {19, 199}, {20, 198}}) {
    CHECK(segment->visible_rows(seq, 200).count() == count);
    CHECK(segment->visible(70, seq) == (seq < 10));
    CHECK(segment->find("r70", seq).has_value() == (seq < 10));
    CHECK(segment->visible_rows(seq, 200).test(3) == (seq < 20));
  }
  CHECK(segment->visible_rows(20, 71).count() == 69);

  store::SegmentEntry entry = disk.entry;
  entry.marks = segment->marked_rows();
  const auto again = must(Segment::open(disk.fs, "db", kDatabase, entry, schema, kKey));
  CHECK(again->visible_rows(0, 200).count() == 198);
  CHECK(again->marked_rows() == entry.marks);
  CHECK(again->find("r3", 0) == std::nullopt);
}

TEST_CASE("fields that were dropped or added after the file was made give no wrong answer") {
  store::Schema old_schema = test_schema();
  Disk disk;
  Chooser choose(3);
  const std::vector<TestRow> rows = random_rows(choose, old_schema, 50, "r");
  const auto table = table_of(old_schema, rows);
  disk.segment(old_schema, {{table.get(), all_rows(*table)}});

  // v2 goes. A new field with the same name, another number and another dimension comes.
  store::Schema schema = old_schema;
  schema.vectors.pop_back();
  schema.vectors.push_back(vector_field(7, "v2", 5, Metric::kDot));
  schema.texts.push_back({8, "new text"});
  schema.fields.push_back(indexed_field(9, "nowhere", filter::FieldType::kBool));
  schema.next_field_id = 10;
  const auto segment = must(Segment::open(disk.fs, "db", kDatabase, disk.entry, schema, kKey));
  CHECK(segment->has_dropped_field(schema));
  CHECK_FALSE(segment->has_dropped_field(old_schema));
  // Today a user can drop vector fields only. A purge depends on this answer for every kind.
  store::Schema without_text = old_schema;
  without_text.texts.pop_back();
  CHECK(segment->has_dropped_field(without_text));
  store::Schema without_index = old_schema;
  without_index.fields.pop_back();
  CHECK(segment->has_dropped_field(without_index));
  for (uint32_t field : {2U, 7U}) {
    CHECK(segment->with_vector(field, 50).count() == 0);
    CHECK(segment->vector(field, 0).empty());
    VectorQuery query;
    query.field = field;
    const std::vector<float> two = {1, 2};
    query.vector = two;
    CHECK(must(segment->search_vector(query, Bitmap(50, true))).hits.empty());
  }
  CHECK(segment->text_source(8) == nullptr);
  CHECK_FALSE(segment->has_text(8, 0));
  CHECK(segment->field_index(9) == nullptr);
  CHECK(segment->field_index(5) != nullptr);
  REQUIRE_OK(segment->check_all(schema));

  // A merge leaves the dropped field out, and makes an index for the new one.
  const auto merged = disk.segment(schema, {{segment.get(), all_rows(*segment)}});
  CHECK_FALSE(merged->has_dropped_field(schema));
  CHECK(merged->field_index(9) != nullptr);
  CHECK(must(store::SegmentReader::open(disk.fs, "db", kDatabase, merged->number(), kKey, std::nullopt))->vectors(2) == nullptr);
}

TEST_CASE("a wrong pick and a row that breaks the schema give an error and no segment") {
  store::Schema schema = test_schema();
  const auto table = table_of(schema, {{"a", {{1, {1, 0, 0, 0}}}, {}, {{"tenant", value("t")}, {"late", value(1)}}}});
  ThreadPool pool(0);
  REQUIRE_OK(build_content(schema, {{table.get(), {0}}}, kKey, pool).status());
  CHECK_CODE(build_content(schema, {{table.get(), {1}}}, kKey, pool).status(), Code::kInvalidArgument);
  CHECK_CODE(build_content(schema, {{nullptr, {}}}, kKey, pool).status(), Code::kInvalidArgument);
  store::Schema other = schema;
  other.vectors[0].dim = 3;
  CHECK_CODE(build_content(other, {{table.get(), {0}}}, kKey, pool).status(), Code::kInvalidArgument);
  other = schema;
  other.fields.push_back(indexed_field(7, "late", filter::FieldType::kString));
  CHECK_CODE(build_content(other, {{table.get(), {0}}}, kKey, pool).status(), Code::kDamaged);
  other = schema;
  other.vectors[0].metric = 9;
  CHECK_CODE(build_content(other, {{table.get(), {0}}}, kKey, pool).status(), Code::kDamaged);
}

TEST_CASE("the file of a segment is in use as long as any object of it lives") {
  const store::Schema schema = test_schema();
  Disk disk;
  const auto table = table_of(schema, {{"a", {}, {}, {}}});
  auto segment = disk.segment(schema, {{table.get(), {0}}});
  const std::weak_ptr<const void> in_use = segment->in_use();
  CHECK(segment->number() == 1);
  CHECK(segment->file_bytes() == disk.entry.bytes);
  CHECK_FALSE(in_use.expired());
  segment.reset();
  CHECK(in_use.expired());
}
