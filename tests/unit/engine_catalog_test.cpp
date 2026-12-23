#include <functional>

#include "engine/catalog.h"
#include "engine_test_rows.h"

using namespace vw;
using namespace vw::test;

namespace {

CollectionSpec docs() {
  CollectionSpec spec;
  spec.name = "docs";
  spec.vectors = {{"v1", 4, Metric::kCosine, "model-1"}};
  spec.texts = {"body"};
  spec.fields = {{"tenant", filter::FieldType::kString}, {"year", filter::FieldType::kInt}};
  return spec;
}

Code code_of(const std::function<void(CollectionSpec&)>& edit) {
  CollectionSpec spec = docs();
  edit(spec);
  return make_schema(spec, 1, 1).status().code();
}

SchemaChange add_vector(const std::string& name, uint32_t dim = 2) {
  SchemaChange change;
  change.add_vector = VectorFieldSpec{name, dim, Metric::kL2, "model-2"};
  return change;
}
SchemaChange drop_vector(const std::string& name) {
  SchemaChange change;
  change.drop_vector = name;
  return change;
}
SchemaChange default_vector(const std::string& name, bool force = false) {
  SchemaChange change;
  change.default_vector = name;
  change.force = force;
  return change;
}

}  // namespace

TEST_CASE("a collection comes back with the fields that it was created with") {
  const store::Schema schema = must(make_schema(docs(), 7, 21));
  CHECK(schema.collection == 7);
  CHECK(schema.version == 21);
  CHECK(schema.next_field_id == 5);
  const CollectionSpec spec = spec_of(schema);
  CHECK(spec.name == "docs");
  REQUIRE(spec.vectors.size() == 1);
  CHECK(spec.vectors[0].name == "v1");
  CHECK(spec.vectors[0].dim == 4);
  CHECK(spec.vectors[0].metric == Metric::kCosine);
  CHECK(spec.vectors[0].model == "model-1");
  CHECK(spec.default_vector == "v1");  // the only field is the default
  CHECK(spec.texts == std::vector<std::string>{"body"});
  REQUIRE(spec.fields.size() == 2);
  CHECK(spec.fields[1].name == "year");
  CHECK(spec.fields[1].type == filter::FieldType::kInt);
}

TEST_CASE("a collection without any field is allowed") {
  CollectionSpec spec;
  spec.name = "bare";
  CHECK(must(make_schema(spec, 1, 1)).default_vector == 0);
}

TEST_CASE("each rule for a new collection is checked") {
  CHECK(code_of([](CollectionSpec&) {}) == Code::kOk);
  const auto many_vectors = [](size_t count) {
    return [count](CollectionSpec& s) {
      for (size_t i = 1; i < count; ++i) s.vectors.push_back({"w" + std::to_string(i), 1, Metric::kDot, ""});
      s.default_vector = "v1";
    };
  };
  const std::string long_name(64, 'n');
  CHECK(code_of([&](CollectionSpec& s) { s.name = long_name; }) == Code::kOk);
  CHECK(code_of([&](CollectionSpec& s) { s.vectors[0].dim = store::kMaxDim; }) == Code::kOk);
  CHECK(code_of(many_vectors(16)) == Code::kOk);
  CHECK(code_of([](CollectionSpec& s) { s.texts = {"v1", "tenant"}; }) == Code::kOk);  // other kinds have other names

  const Code bad = Code::kInvalidArgument;
  for (const std::string& name : {std::string(), long_name + "n", std::string("a b"), std::string("a/b"), std::string("\xC3\xA9"), std::string("a\0b", 3)}) {
    CAPTURE(name);
    CHECK(code_of([&](CollectionSpec& s) { s.name = name; }) == bad);
    CHECK(code_of([&](CollectionSpec& s) { s.vectors[0].name = name; }) == bad);
    CHECK(code_of([&](CollectionSpec& s) { s.texts[0] = name; }) == bad);
    CHECK(code_of([&](CollectionSpec& s) { s.fields[0].name = name; }) == bad);
  }
  CHECK(code_of([](CollectionSpec& s) { s.vectors[0].dim = 0; }) == bad);
  CHECK(code_of([](CollectionSpec& s) { s.vectors[0].metric = Metric{0}; }) == bad);
  CHECK(code_of([](CollectionSpec& s) { s.vectors[0].metric = Metric{4}; }) == bad);
  CHECK(code_of([](CollectionSpec& s) { s.vectors[0].model = "\xFF"; }) == bad);
  CHECK(code_of([](CollectionSpec& s) { s.fields[0].type = filter::FieldType{0}; }) == bad);
  CHECK(code_of([](CollectionSpec& s) { s.fields[0].type = filter::FieldType{5}; }) == bad);
  CHECK(code_of([](CollectionSpec& s) { s.default_vector = "v2"; }) == bad);
  CHECK(code_of([](CollectionSpec& s) { s.vectors.push_back({"v2", 1, Metric::kDot, ""}); }) == bad);  // no default named
  CHECK(code_of([](CollectionSpec& s) { s.vectors.push_back(s.vectors[0]); }) == Code::kInvalidArgument);
  CHECK(code_of([](CollectionSpec& s) { s.texts.push_back("body"); }) == Code::kInvalidArgument);
  CHECK(code_of([](CollectionSpec& s) { s.fields.push_back(s.fields[0]); }) == Code::kInvalidArgument);
  CHECK(code_of([](CollectionSpec& s) { s.vectors[0].dim = store::kMaxDim + 1; }) == Code::kTooLarge);
  CHECK(code_of([](CollectionSpec& s) { s.vectors[0].model = std::string(513, 'm'); }) == Code::kTooLarge);
  CHECK(code_of(many_vectors(17)) == Code::kTooLarge);
}

TEST_CASE("A2-4: a new field with the name of a dropped one gets a new number") {
  store::Schema schema = must(make_schema(docs(), 1, 1));
  const uint32_t old_number = find_vector(schema, "v1")->id;
  schema = must(change_schema(schema, add_vector("v2"), {}, 2));
  CHECK(schema.version == 2);
  CHECK_CODE(change_schema(schema, drop_vector("v1"), {}, 3).status(), Code::kInvalidArgument);  // it is the default
  schema = must(change_schema(schema, default_vector("v2"), {}, 3));
  schema = must(change_schema(schema, drop_vector("v1"), {}, 4));
  CHECK(find_vector(schema, "v1") == nullptr);
  CHECK(find_vector(schema, old_number) == nullptr);
  schema = must(change_schema(schema, add_vector("v1"), {}, 5));
  CHECK(find_vector(schema, "v1")->id > find_vector(schema, "v2")->id);
  CHECK(find_vector(schema, "v1")->id != old_number);
}

TEST_CASE("the first vector field of a collection becomes the default") {
  CollectionSpec spec;
  spec.name = "docs";
  store::Schema schema = must(make_schema(spec, 1, 1));
  schema = must(change_schema(schema, add_vector("v1"), {}, 2));
  CHECK(spec_of(schema).default_vector == "v1");
  schema = must(change_schema(schema, add_vector("v2"), {}, 3));
  CHECK(spec_of(schema).default_vector == "v1");
}

TEST_CASE("the default vector switches only when every row has the new one, or with force") {
  store::Schema schema = must(make_schema(docs(), 1, 1));
  schema = must(change_schema(schema, add_vector("v2"), {}, 2));
  Totals totals;
  totals.rows = 5;
  totals.vectors[find_vector(schema, "v1")->id] = 5;
  const Status refused = change_schema(schema, default_vector("v2"), totals, 3).status();
  CHECK_CODE(refused, Code::kInvalidArgument);
  CHECK(refused.message().find("5 rows") != std::string::npos);
  totals.vectors[find_vector(schema, "v2")->id] = 4;
  CHECK(change_schema(schema, default_vector("v2"), totals, 3).status().message().find("1 rows") != std::string::npos);
  CHECK(spec_of(must(change_schema(schema, default_vector("v2", true), totals, 3))).default_vector == "v2");
  totals.vectors[find_vector(schema, "v2")->id] = 5;
  CHECK(spec_of(must(change_schema(schema, default_vector("v2"), totals, 3))).default_vector == "v2");
}

TEST_CASE("a change of the fields has exactly one action, and its names are checked") {
  const store::Schema schema = must(make_schema(docs(), 1, 1));
  CHECK_CODE(change_schema(schema, {}, {}, 2).status(), Code::kInvalidArgument);
  SchemaChange two = add_vector("v2");
  two.add_text = "title";
  CHECK_CODE(change_schema(schema, two, {}, 2).status(), Code::kInvalidArgument);
  SchemaChange forced = add_vector("v2");
  forced.force = true;
  CHECK_CODE(change_schema(schema, forced, {}, 2).status(), Code::kInvalidArgument);
  CHECK_CODE(change_schema(schema, drop_vector("none"), {}, 2).status(), Code::kNotFound);
  CHECK_CODE(change_schema(schema, default_vector("none"), {}, 2).status(), Code::kNotFound);
  CHECK_CODE(change_schema(schema, add_vector("v1"), {}, 2).status(), Code::kAlreadyExists);
  SchemaChange text;
  text.add_text = "body";
  CHECK_CODE(change_schema(schema, text, {}, 2).status(), Code::kAlreadyExists);
  text.add_text = "title";
  CHECK(spec_of(must(change_schema(schema, text, {}, 2))).texts == std::vector<std::string>{"body", "title"});
  SchemaChange field;
  field.add_field = IndexedFieldSpec{"tenant", filter::FieldType::kInt};
  CHECK_CODE(change_schema(schema, field, {}, 2).status(), Code::kAlreadyExists);
  field.add_field->name = "lang";
  CHECK(must(change_schema(schema, field, {}, 2)).fields.back().name == "lang");
}

TEST_CASE("a new indexed field is refused when a visible row has a value of another type") {
  Memtable table(kKey);
  table.add(prepared({"good", {}, {}, {{"lang", value("de")}}}), 1);
  table.add(prepared({"without", {}, {}, {}}), 2);
  const uint32_t wrong = table.add(prepared({"wrong", {}, {}, {{"lang", value(5)}}}), 3);
  const IndexedFieldSpec lang{"lang", filter::FieldType::kString};
  const Status refused = check_values(lang, table, 3);
  CHECK_CODE(refused, Code::kInvalidArgument);
  CHECK(refused.message().find("wrong") != std::string::npos);
  REQUIRE_OK(check_values(lang, table, 2));  // not visible yet
  table.mark(wrong, 4);
  REQUIRE_OK(check_values(lang, table, 4));  // not visible any more
}

TEST_CASE("a logged schema must follow from the schema before it") {
  const store::Schema before = must(change_schema(must(make_schema(docs(), 1, 1)), add_vector("v2"), {}, 2));
  store::Schema dropped = must(change_schema(before, drop_vector("v2"), {}, 3));
  REQUIRE_OK(check_next_schema(nullptr, before, 2));
  REQUIRE_OK(check_next_schema(&before, dropped, 3));
  REQUIRE_OK(check_next_schema(&dropped, must(change_schema(dropped, add_vector("v2"), {}, 4)), 4));
  CHECK_CODE(check_next_schema(&before, dropped, 4), Code::kDamaged);  // the seq of another request

  const auto faulty = [&](const std::function<void(store::Schema&)>& edit) {
    store::Schema after = before;
    after.version = 3;
    edit(after);
    REQUIRE_OK(store::check_schema(after));
    return check_next_schema(&before, after, 3);
  };
  REQUIRE_OK(faulty([](store::Schema&) {}));
  CHECK_CODE(faulty([](store::Schema& s) { s.name = "other"; }), Code::kDamaged);
  CHECK_CODE(faulty([](store::Schema& s) { s.vectors[0].dim = 5; }), Code::kDamaged);
  CHECK_CODE(faulty([](store::Schema& s) { s.vectors[0].metric = 2; }), Code::kDamaged);
  CHECK_CODE(faulty([](store::Schema& s) { s.vectors[1].metric = 9; }), Code::kDamaged);
  CHECK_CODE(faulty([](store::Schema& s) { std::swap(s.texts[0].id, s.fields[0].id); }), Code::kDamaged);
  CHECK_CODE(faulty([](store::Schema& s) { s.fields[0].type = 2; }), Code::kDamaged);
  // Only a vector field can be dropped. A new field with the same name would change the type of old rows.
  CHECK_CODE(faulty([](store::Schema& s) { s.texts.erase(s.texts.begin()); }), Code::kDamaged);
  CHECK_CODE(faulty([](store::Schema& s) { s.fields.erase(s.fields.begin()); }), Code::kDamaged);
  CHECK_CODE(faulty([](store::Schema& s) {
    s.fields[0].type = s.fields[0].type == 1 ? 2 : 1;
    s.fields[0].id = s.next_field_id++;
  }), Code::kDamaged);
  dropped.next_field_id = find_vector(before, "v2")->id;  // it forgets that the number was used
  CHECK_CODE(check_next_schema(&before, dropped, 3), Code::kDamaged);
  store::Schema again = must(change_schema(before, drop_vector("v2"), {}, 3));
  const store::Schema reused_base = again;
  again.vectors.push_back(*find_vector(before, "v2"));
  CHECK_CODE(check_next_schema(&reused_base, again, 3), Code::kDamaged);
}
