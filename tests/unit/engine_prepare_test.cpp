#include <cmath>
#include <functional>
#include <limits>

#include "engine/catalog.h"
#include "engine/prepare.h"
#include "engine_test_rows.h"

using namespace vw;
using namespace vw::test;

namespace {

store::Schema schema() {
  CollectionSpec spec;
  spec.name = "docs";
  spec.vectors = {{"unit", 2, Metric::kCosine, ""}, {"free", 2, Metric::kDot, ""}};
  spec.default_vector = "unit";
  spec.texts = {"title", "body"};
  spec.fields = {{"year", filter::FieldType::kInt}};
  return must(make_schema(spec, 1, 1));
}

Row user_row() {
  return {"a", {{"unit", {3, 4}}, {"free", {3, 4}}}, {{"title", "Hello hello"}, {"body", "x"}}, {{"year", value(2026)}, {"free", value("text")}}};
}

Code code_after(const std::function<void(Row&)>& edit) {
  Row row = user_row();
  edit(row);
  return prepare_row(schema(), row).status().code();
}

filter::Object metadata_of(const PreparedRow& row) { return must(filter::read_object(row.stored.metadata)); }

// Puts a row into a memtable, changes it, and returns the result.
Result<PreparedRow> change(const Row& row, std::vector<RowChange> changes) {
  Memtable table(kKey);
  set_metrics(table, schema());
  table.add(must(prepare_row(schema(), row)), 1);
  ChangedRow changed = must(ChangedRow::load(schema(), table, 0));
  for (RowChange& one : changes) changed.apply(must(prepare_change(schema(), std::move(one))));
  return std::move(changed).finish(schema());
}

}  // namespace

TEST_CASE("a user row becomes a row with field numbers, unit vectors and counted words") {
  const PreparedRow row = must(prepare_row(schema(), user_row()));
  CHECK(row.stored.id == "a");
  REQUIRE(row.stored.vectors.size() == 2);
  CHECK(row.stored.vectors[0] == StoredVector{1, {0.6F, 0.8F}});
  CHECK(row.stored.vectors[1] == StoredVector{2, {3, 4}});
  CHECK(row.stored.texts == std::vector<StoredText>{{3, "Hello hello"}, {4, "x"}});
  REQUIRE(row.words.at(3).words.size() == 1);
  CHECK(row.words.at(3).words[0].word == "hello");
  CHECK(row.words.at(3).length == 2);
  CHECK(filter::equal(metadata_of(row).at("year"), value(2026)));
}

TEST_CASE("each rule for a user row is checked") {
  const Code bad = Code::kInvalidArgument;
  CHECK(code_after([](Row&) {}) == Code::kOk);
  CHECK(code_after([](Row& r) { r = {"only an id", {}, {}, {}}; }) == Code::kOk);
  CHECK(code_after([](Row& r) { r.id.clear(); }) == bad);
  CHECK(code_after([](Row& r) { r.id = "a\nb"; }) == bad);
  CHECK(code_after([](Row& r) { r.vectors["other"] = {1, 2}; }) == Code::kNotFound);
  CHECK(code_after([](Row& r) { r.texts["other"] = "x"; }) == Code::kNotFound);
  CHECK(code_after([](Row& r) { r.vectors["free"] = {1}; }) == bad);
  CHECK(code_after([](Row& r) { r.vectors["free"] = {}; }) == bad);
  CHECK(code_after([](Row& r) { r.vectors["free"] = {1, std::numeric_limits<float>::infinity()}; }) == bad);
  CHECK(code_after([](Row& r) { r.vectors["free"] = {2e18F, 0}; }) == bad);
  CHECK(code_after([](Row& r) { r.vectors["unit"] = {0, 0}; }) == bad);
  CHECK(code_after([](Row& r) { r.texts["body"] = "\xC0\x80"; }) == bad);
  CHECK(code_after([](Row& r) { r.metadata["year"] = value("2026"); }) == bad);
  CHECK(code_after([](Row& r) { r.metadata["year"] = null_value(); }) == Code::kOk);
  CHECK(code_after([](Row& r) { r.metadata["x"] = value(std::nan("")); }) == bad);
  // The limit for text counts all fields of the row together.
  CHECK(code_after([](Row& r) { r.texts = {{"title", ""}, {"body", std::string(kMaxTextOfRow, 't')}}; }) == Code::kOk);
  CHECK(code_after([](Row& r) { r.texts = {{"title", "t"}, {"body", std::string(kMaxTextOfRow, 't')}}; }) == Code::kTooLarge);
  CHECK(code_after([](Row& r) { r.metadata["x"] = value(std::string(filter::kMaxMetadataBytes, 'm')); }) == Code::kTooLarge);
}

TEST_CASE("a change keeps every part that it does not name") {
  RowChange only_year;
  only_year.id = "a";
  only_year.metadata["year"] = value(1999);
  const PreparedRow before = must(prepare_row(schema(), user_row()));
  const PreparedRow after = must(change(user_row(), {only_year}));
  CHECK(after.stored.vectors == before.stored.vectors);
  CHECK(after.stored.texts == before.stored.texts);
  CHECK(after.words.at(3).length == 2);
  CHECK(after.words.size() == 2);
  CHECK(filter::equal(metadata_of(after).at("year"), value(1999)));
  CHECK(filter::equal(metadata_of(after).at("free"), value("text")));
}

TEST_CASE("a change can replace and remove each part") {
  RowChange first;
  first.id = "a";
  first.vectors["unit"] = std::nullopt;
  first.vectors["free"] = std::vector<float>{7, 8};
  first.texts["title"] = std::nullopt;
  first.texts["body"] = "one two three";
  first.metadata["year"] = std::nullopt;
  first.metadata["none"] = std::nullopt;  // removing nothing is fine
  const PreparedRow after = must(change(user_row(), {first}));
  CHECK(after.stored.vectors == std::vector<StoredVector>{{2, {7, 8}}});
  CHECK(after.stored.texts == std::vector<StoredText>{{4, "one two three"}});
  CHECK(after.words.size() == 1);
  CHECK(after.words.at(4).length == 3);
  CHECK(!metadata_of(after).contains("year"));

  RowChange second;
  second.id = "a";
  second.texts["body"] = "four";
  const PreparedRow both = must(change(user_row(), {first, second}));  // the later one wins, part by part
  CHECK(both.stored.texts == std::vector<StoredText>{{4, "four"}});
  CHECK(both.words.at(4).length == 1);
  CHECK(both.stored.vectors == after.stored.vectors);
}

TEST_CASE("each rule for a change is checked, also for the row that comes out") {
  const auto code = [](const std::function<void(RowChange&)>& edit) {
    RowChange change;
    change.id = "a";
    edit(change);
    return prepare_change(schema(), change).status().code();
  };
  CHECK(code([](RowChange&) {}) == Code::kOk);
  CHECK(code([](RowChange& c) { c.id.clear(); }) == Code::kInvalidArgument);
  CHECK(code([](RowChange& c) { c.vectors["other"] = std::nullopt; }) == Code::kNotFound);
  CHECK(code([](RowChange& c) { c.texts["other"] = std::nullopt; }) == Code::kNotFound);
  CHECK(code([](RowChange& c) { c.vectors["unit"] = std::vector<float>{0, 0}; }) == Code::kInvalidArgument);
  CHECK(code([](RowChange& c) { c.texts["body"] = "\xFF"; }) == Code::kInvalidArgument);
  CHECK(code([](RowChange& c) { c.metadata["year"] = value(1.5); }) == Code::kInvalidArgument);
  CHECK(code([](RowChange& c) { c.metadata["x"] = value(std::nan("")); }) == Code::kInvalidArgument);

  Row half = user_row();
  half.texts = {{"title", std::string(kMaxTextOfRow / 2, 't')}};
  half.metadata["big"] = value(std::string(filter::kMaxMetadataBytes / 2, 'm'));
  RowChange other_half;
  other_half.id = "a";
  other_half.texts["body"] = std::string(kMaxTextOfRow / 2 + 1, 't');
  CHECK_CODE(change(half, {other_half}).status(), Code::kTooLarge);
  other_half.texts.clear();
  other_half.metadata["more"] = value(std::string(filter::kMaxMetadataBytes / 2, 'm'));
  CHECK_CODE(change(half, {other_half}).status(), Code::kTooLarge);
}

TEST_CASE("a stored row comes back with its words, and each fault in it is damage") {
  const PreparedRow good = must(prepare_row(schema(), user_row()));
  const PreparedRow again = must(prepare_stored(schema(), good.stored));
  CHECK(again.stored == good.stored);
  CHECK(again.words.at(3).length == 2);
  CHECK(again.words.size() == 2);

  const std::vector<std::pair<const char*, std::function<void(StoredRow&)>>> faults = {
      {"id with a control character", [](StoredRow& r) { r.id = "\x01"; }},
      {"unknown vector field", [](StoredRow& r) { r.vectors[1].field = 9; }},
      {"text field as vector field", [](StoredRow& r) { r.vectors[1].field = 3; }},
      {"other dimension", [](StoredRow& r) { r.vectors[1].values.push_back(1); }},
      {"not a unit vector", [](StoredRow& r) { r.vectors[0].values = {3, 4}; }},
      {"too long", [](StoredRow& r) { r.vectors[1].values = {2e18F, 0}; }},
      {"unknown text field", [](StoredRow& r) { r.texts[1].field = 1; }},
      {"text is not UTF-8", [](StoredRow& r) { r.texts[1].text = "\xFF"; }},
      {"metadata is cut", [](StoredRow& r) { r.metadata.pop_back(); }},
      {"value of another type", [](StoredRow& r) {
         ByteWriter out;
         filter::write_object(out, {{"year", value("x")}});
         r.metadata = out.take();
       }},
  };
  for (const auto& [name, edit] : faults) {
    CAPTURE(name);
    StoredRow row = good.stored;
    edit(row);
    CHECK_CODE(prepare_stored(schema(), row).status(), Code::kDamaged);
  }
}

TEST_CASE("A8: a prepared row is checked again when the schema has changed") {
  const StoredRow row = must(prepare_row(schema(), user_row())).stored;
  REQUIRE_OK(check_row(schema(), row));
  store::Schema dropped = schema();
  dropped.vectors.pop_back();
  CHECK_CODE(check_row(dropped, row), Code::kNotFound);
  store::Schema stricter = schema();
  stricter.fields.push_back({stricter.next_field_id++, "free", 2});
  CHECK_CODE(check_row(stricter, row), Code::kInvalidArgument);
}
