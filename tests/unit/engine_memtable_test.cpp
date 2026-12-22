#include <algorithm>
#include <random>

#include "engine/stable_array.h"
#include "engine_test_rows.h"

using namespace vw;
using namespace vw::test;

namespace {

using Rows = std::vector<uint32_t>;

VectorAnswer search(const RowSource& source, uint32_t field, const std::vector<float>& query, uint32_t k, const Bitmap& allowed) {
  VectorQuery q;
  q.field = field;
  q.vector = query;
  q.k = k;
  return must(source.search_vector(q, allowed));
}

Rows rows_of(const VectorAnswer& answer) {
  Rows out;
  for (const VectorHit& hit : answer.hits) out.push_back(hit.row);
  return out;
}

Rows with_word(const RowSource& source, uint32_t field, const std::string& word) {
  Rows out;
  const auto lock = source.text_lock();
  const text::Source* words = source.text_source(field);
  if (words != nullptr) words->visit(word, [&](const text::Posting& posting) { out.push_back(posting.row); });
  return out;
}

}  // namespace

TEST_CASE("the items of a growing array lie in blocks without a gap") {
  for (const auto& [smallest, largest] : std::vector<std::pair<uint32_t, uint32_t>>{{0, 0}, {0, 5}, {3, 3}, {3, 10}}) {
    const BlockPlan plan(smallest, largest);
    uint32_t block = 0;
    uint32_t offset = 0;
    uint32_t reserved = 0;
    for (uint32_t item = 0; item < 40'000; ++item) {
      const BlockPlan::Place place = plan.place(item);
      REQUIRE(place.block == block);
      REQUIRE(place.offset == offset);
      if (offset == 0) reserved += place.size;
      REQUIRE(reserved <= item + 1 + std::max(1U << smallest, item / 8));
      if (++offset == place.size) {
        offset = 0;
        ++block;
      }
    }
    // The last item of the largest array has a place too.
    const BlockPlan::Place last = plan.place(UINT32_MAX - 1);
    CHECK(last.size == 1U << largest);
    CHECK(last.offset == (UINT32_MAX - 1) % last.size);
  }
}

TEST_CASE("bytes of every size keep their place") {
  StableBytes bytes;
  std::mt19937_64 random(1);
  std::vector<std::pair<std::span<uint8_t>, uint8_t>> parts;
  uint64_t used = 0;
  for (int i = 0; i < 3000; ++i) {
    const size_t size = random() % (i % 50 == 0 ? 100'000 : 300);
    parts.emplace_back(bytes.add(size), static_cast<uint8_t>(random()));
    std::fill(parts.back().first.begin(), parts.back().first.end(), parts.back().second);
    used += size;
    REQUIRE(bytes.memory_bytes() <= used + used / 3 + 1100 + 24 * static_cast<uint64_t>(i));
  }
  for (const auto& [part, value] : parts) {
    REQUIRE(std::all_of(part.begin(), part.end(), [&](uint8_t byte) { return byte == value; }));
  }
}

TEST_CASE("a memtable returns every part of a row, and says which parts are missing") {
  Memtable table(kKey);
  table.set_metric(1, Metric::kDot, 2);
  table.set_metric(4, Metric::kL2, 3);
  CHECK(table.row_count() == 0);
  CHECK(table.find("a", 9) == std::nullopt);
  CHECK(table.add(prepared({"a", {{1, {1, 2}}}, {{2, "Hello hello"}, {3, ""}}, {{"year", value(7)}}}), 1) == 0);
  CHECK(table.add(prepared({"bb", {{1, {3, 4}}, {4, {5, 6, 7}}}, {}, {}}), 2) == 1);

  CHECK(table.id(0) == "a");
  CHECK(table.id(1) == "bb");
  CHECK(filter::equal({must(filter::read_object(table.metadata(0)))}, {filter::Object{{"year", value(7)}}}));
  CHECK(table.metadata(1).empty());
  CHECK(std::ranges::equal(table.vector(1, 1), std::vector<float>{3, 4}));
  CHECK(std::ranges::equal(table.vector(4, 1), std::vector<float>{5, 6, 7}));
  CHECK(table.vector(4, 0).empty());
  CHECK(table.vector(99, 0).empty());
  CHECK(must(table.text(2, 0)) == "Hello hello");
  CHECK(must(table.text(3, 0)) == "");  // an empty text is a text
  CHECK(table.has_text(3, 0));
  CHECK(must(table.text(2, 1)) == std::nullopt);
  CHECK_FALSE(table.has_text(2, 1));
  CHECK(rows_in(table.with_vector(1, 2)) == Rows{0, 1});
  CHECK(rows_in(table.with_vector(4, 2)) == Rows{1});
  CHECK(rows_in(table.with_vector(4, 1)).empty());
  CHECK(rows_in(table.with_vector(99, 2)).empty());
  CHECK(table.field_index(5) == nullptr);
  const auto lock = table.text_lock();
  CHECK(table.text_source(99) == nullptr);
  CHECK(table.text_source(2)->length_of(0) == 2);
  CHECK(table.text_source(2)->length_of(1) == 0);
  CHECK(table.text_source(3)->row_count() == 2);
}

TEST_CASE("each reader finds the version of an id that belongs to its seq") {
  Memtable table(kKey);
  CHECK(table.add(prepared({"a", {}, {}, {{"v", value(1)}}}), 10) == 0);
  table.mark(0, 20);  // replaced: the new version has the same seq
  CHECK(table.add(prepared({"a", {}, {}, {{"v", value(2)}}}), 20) == 1);
  table.mark(1, 30);  // deleted
  CHECK(table.add(prepared({"b", {}, {}, {}}), 40) == 2);
  CHECK(table.add(prepared({"a", {}, {}, {{"v", value(3)}}}), 50) == 3);

  using Found = std::optional<uint32_t>;
  const std::vector<std::pair<uint64_t, Found>> expected = {{9, {}},  {10, 0},  {19, 0},  {20, 1}, {29, 1},
                                                            {30, {}}, {49, {}}, {50, 3}, {UINT64_MAX - 1, 3}};
  for (const auto& [seq, row] : expected) {
    CAPTURE(seq);
    CHECK(table.find("a", seq) == row);
    for (uint32_t r : {0U, 1U, 3U}) CHECK(table.visible(r, seq) == (row == Found(r)));
  }
  CHECK(rows_in(table.visible_rows(20, 4)) == Rows{1});
  CHECK(rows_in(table.visible_rows(45, 4)) == Rows{2});
  CHECK(rows_in(table.visible_rows(50, 3)) == Rows{2});  // the reader saw only three rows
  CHECK(table.deleted_seq(0) == 20);
  CHECK(table.deleted_seq(3) == kNeverDeleted);
}

TEST_CASE("a scan of a memtable finds rows by their own number, also when rows lack a vector") {
  Memtable table(kKey);
  table.set_metric(7, Metric::kDot, 1);
  for (uint32_t row = 0; row < 500; ++row) {
    TestRow r{"id" + std::to_string(row), {}, {}, {}};
    if (row % 3 == 1) r.vectors[7] = {static_cast<float>(row)};
    table.add(prepared(r), 1);
  }
  CHECK(rows_of(search(table, 7, {1}, 3, Bitmap(500, true))) == Rows{499, 496, 493});
  CHECK(rows_of(search(table, 7, {1}, 3, Bitmap(490, true))) == Rows{487, 484, 481});  // rows that came later
  Bitmap some(500);
  for (uint32_t row : {0U, 4U, 5U, 100U}) some.set(row);
  CHECK(rows_of(search(table, 7, {1}, 10, some)) == Rows{100, 4});
  CHECK(rows_of(search(table, 8, {1}, 10, some)).empty());
  VectorQuery wrong;
  wrong.field = 7;
  const std::vector<float> two = {1, 2};
  wrong.vector = two;
  CHECK_CODE(table.search_vector(wrong, some).status(), Code::kInvalidArgument);
  wrong.vector = std::span(two).first(1);
  CHECK_CODE(table.search_vector(wrong, Bitmap(501)).status(), Code::kInvalidArgument);
}

TEST_CASE("equal scores in a memtable are ordered by id, over all blocks") {
  Memtable table(kKey);
  table.set_metric(1, Metric::kL2, 2);
  std::vector<std::pair<std::string, uint32_t>> ids;
  std::mt19937_64 random(5);
  for (uint32_t row = 0; row < 400; ++row) {
    ids.emplace_back("id" + std::to_string(random() % 1'000'000'000), row);
    table.add(prepared({ids.back().first, {{1, {1, 1}}}, {}, {}}), 1);
  }
  std::sort(ids.begin(), ids.end());
  Rows expected;
  for (uint32_t i = 0; i < 25; ++i) expected.push_back(ids[i].second);
  CHECK(rows_of(search(table, 1, {0, 0}, 25, Bitmap(400, true))) == expected);
}

TEST_CASE("a memtable search stops when it is asked to, and keeps the rows that it compared") {
  Memtable table(kKey);
  table.set_metric(1, Metric::kDot, 1);
  for (uint32_t row = 0; row < 1000; ++row) table.add(prepared({"r" + std::to_string(row), {{1, {1}}}, {}, {}}), 1);
  int questions = 0;
  VectorQuery query;
  query.field = 1;
  const std::vector<float> one = {1};
  query.vector = one;
  query.k = 1000;
  query.should_stop = [&] { return ++questions > 5; };
  const VectorAnswer answer = must(table.search_vector(query, Bitmap(1000, true)));
  CHECK(answer.stopped);
  CHECK_FALSE(answer.used_graph);
  CHECK(answer.hits.size() > 0);
  CHECK(answer.hits.size() < 1000);
}

TEST_CASE("the words of a memtable name the rows, also when most rows have no text") {
  Memtable table(kKey);
  for (uint32_t row = 0; row < 300; ++row) {
    TestRow r{std::to_string(row), {}, {}, {}};
    if (row < 5 || row % 50 == 0) r.texts[2] = "red" + std::string(row % 4, '!') + (row % 100 == 0 ? " blue blue" : "");
    table.add(prepared(r), 1);
  }
  CHECK(with_word(table, 2, "red") == Rows{0, 1, 2, 3, 4, 50, 100, 150, 200, 250});
  CHECK(with_word(table, 2, "blue") == Rows{0, 100, 200});
  CHECK(with_word(table, 2, "green").empty());
  const auto lock = table.text_lock();
  const text::Source* words = table.text_source(2);
  CHECK(words->row_count() == 300);
  for (uint32_t row = 0; row < 300; ++row) {
    const bool has = row < 5 || row % 50 == 0;
    REQUIRE(words->length_of(row) == (!has ? 0U : row % 100 == 0 ? 3U : 1U));
    REQUIRE(table.has_text(2, row) == has);
  }
}

TEST_CASE("totals follow each row, count an empty text, and forget a dropped field") {
  store::Schema schema;
  schema.vectors = {vector_field(1, "v", 1, Metric::kDot)};
  schema.texts = {{2, "body"}};
  Memtable table(kKey);
  set_metrics(table, schema);
  table.set_metric(9, Metric::kDot, 1);
  table.add(prepared({"a", {{1, {1}}}, {{2, "one two two"}}, {}}), 1);
  table.add(prepared({"b", {}, {{2, ""}}, {}}), 2);
  table.add(prepared({"c", {{9, {1}}}, {{8, "field 8 was dropped"}}, {}}), 3);
  Totals totals;
  for (uint32_t row = 0; row < 3; ++row) totals.add(schema, table, row);
  CHECK(totals.rows == 3);
  CHECK(totals.vectors == std::map<uint32_t, uint64_t>{{1, 1}});
  CHECK(totals.texts.at(2).rows == 2);
  CHECK(totals.texts.at(2).words == 3);
  CHECK(totals.texts.size() == 1);
  CHECK(totals == Totals::count(schema, {&table}, 3));
  CHECK_FALSE(totals == Totals::count(schema, {&table}, 1));

  totals.remove(schema, table, 0);
  table.mark(0, 4);
  CHECK(totals == Totals::count(schema, {&table}, 4));  // the entry for field 1 is zero here and missing there
  CHECK(totals.rows == 2);
  totals.forget(2);
  CHECK(totals.texts.empty());
}

TEST_CASE("an id has 1 to 512 bytes, valid UTF-8 and no control characters") {
  REQUIRE_OK(check_id("a"));
  REQUIRE_OK(check_id(std::string(512, 'x')));
  REQUIRE_OK(check_id("\xE2\x82\xAC \xF0\x9F\x98\x80"));
  for (const std::string& bad : {std::string(), std::string("a\0b", 3), std::string("a\nb"),
                                 std::string("\x7F"), std::string("\xC2\x85"), std::string("\xFF"), std::string("a\xE2\x82")}) {
    CHECK_CODE(check_id(bad), Code::kInvalidArgument);
  }
  CHECK_CODE(check_id(std::string(513, 'x')), Code::kTooLarge);
}

TEST_CASE("a schema with an unknown metric or type is damaged") {
  store::Schema schema;
  schema.vectors = {vector_field(1, "v", 1, Metric::kL2)};
  schema.fields = {indexed_field(2, "f", filter::FieldType::kBool)};
  REQUIRE_OK(check_kinds(schema));
  for (const uint8_t bad : std::initializer_list<uint8_t>{0, 4, 255}) {
    schema.vectors[0].metric = bad;
    CHECK_CODE(check_kinds(schema), Code::kDamaged);
  }
  schema.vectors[0].metric = 1;
  for (const uint8_t bad : std::initializer_list<uint8_t>{0, 5, 255}) {
    schema.fields[0].type = bad;
    CHECK_CODE(check_kinds(schema), Code::kDamaged);
  }
}
