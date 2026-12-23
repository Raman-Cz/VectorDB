// The index of one field, built from stored metadata without a copy of each value. A flush and a
// merge build it in this way.
#include <algorithm>
#include <random>

#include "filter/filter.h"
#include "filter/stored_value.h"
#include "test_util.h"

using namespace vw;
using namespace vw::filter;

namespace {

Bytes stored(const Object& object) {
  ByteWriter out;
  write_object(out, object);
  return out.take();
}

Value random_value(std::mt19937_64& random, FieldType type) {
  if (random() % 6 == 0) return {nullptr};
  switch (type) {
    case FieldType::kString: return {std::string(random() % 40, static_cast<char>('a' + random() % 4))};
    case FieldType::kInt: return {static_cast<int64_t>(random() % 20) - 10};
    case FieldType::kFloat: return random() % 2 == 0 ? Value{static_cast<int64_t>(random() % 9)} : Value{static_cast<double>(random() % 9) / 2};
    case FieldType::kBool: return {random() % 2 == 0};
  }
  return {nullptr};
}

std::optional<StoredValue> find_from_front(ByteSpan object, std::string_view key) {
  uint32_t at = 0;
  return find_value(object, key, at);
}

const std::vector<FieldType> kTypes = {FieldType::kString, FieldType::kInt, FieldType::kFloat, FieldType::kBool};

}  // namespace

TEST_CASE("an index built from stored metadata has the same bytes as one built from values") {
  std::mt19937_64 random(test::seed_or(3));
  for (int round = 0; round < 400; ++round) {
    const FieldType type = kTypes[random() % 4];
    const size_t rows = random() % 300;
    std::vector<std::optional<Value>> values;
    std::vector<Bytes> metadata;
    for (size_t row = 0; row < rows; ++row) {
      Object object = {{"before", {int64_t{1}}}, {"z", {List{{1}, {"field"}}}}};
      values.emplace_back();
      if (random() % 4 != 0) object["field"] = *(values.back() = random_value(random, type));
      metadata.push_back(stored(object));
    }
    ByteWriter expected;
    test::must(FieldIndex::build(type, values)).write(expected);
    const auto value_of = [&](uint32_t row) { return find_from_front(metadata[row], "field"); };
    const FieldIndex index = test::must(FieldIndex::build(type, static_cast<uint32_t>(rows), value_of));
    ByteWriter whole;
    index.write(whole);
    REQUIRE(std::ranges::equal(whole.span(), expected.span()));
    // The same again in pieces.
    Bytes all;
    ByteWriter out;
    REQUIRE_OK(index.write(out, [&](ByteWriter& piece) -> Status {
      const Bytes bytes = piece.take();
      piece = ByteWriter();
      all.insert(all.end(), bytes.begin(), bytes.end());
      return {};
    }));
    all.insert(all.end(), out.span().begin(), out.span().end());
    REQUIRE(std::ranges::equal(all, expected.span()));
  }
}

TEST_CASE("find_value finds each entry of an object and no other name") {
  const Object object = {{"", {true}}, {"a", {"x"}}, {"ab", {int64_t{7}}}, {"b", {Object{{"c", {1.5}}}}}, {"n", {nullptr}}};
  const Bytes bytes = stored(object);
  for (const auto& [key, value] : object) {
    CAPTURE(key);
    const std::optional<StoredValue> found = find_from_front(bytes, key);
    REQUIRE(found.has_value());
    CHECK(found->data.index() == view_of(value).data.index());
  }
  CHECK(std::get<std::string_view>(find_from_front(bytes, "a")->data) == "x");
  CHECK(std::get<int64_t>(find_from_front(bytes, "ab")->data) == 7);
  for (const char* key : {"aa", "c", "o", "abc"}) CHECK_FALSE(find_from_front(bytes, key).has_value());
  CHECK_FALSE(find_from_front({}, "a").has_value());
}

TEST_CASE("a FieldFinder gives the values of every field, in any order of the fields") {
  std::mt19937_64 random(test::seed_or(7));
  std::vector<Object> objects;
  std::vector<Bytes> metadata;
  for (int row = 0; row < 60; ++row) {
    Object& object = objects.emplace_back();
    for (int field = 0; field < 12; ++field) {
      if (random() % 3 != 0) object["f" + std::to_string(field)] = {static_cast<int64_t>(random() % 100)};
    }
    metadata.push_back(stored(object));
  }
  const auto object_of = [&](uint32_t row) -> ByteSpan { return metadata[row]; };
  for (const bool rising : {true, false}) {
    CAPTURE(rising);
    FieldFinder finder(60, object_of);
    for (int step = 0; step < 14; ++step) {
      const std::string name = rising ? std::string("f") + "0123456789a"[std::min(step, 10)] : "f" + std::to_string(random() % 14);
      finder.look_for(name);
      for (uint32_t row = 0; row < 60; ++row) {
        const auto expected = objects[row].find(name);
        const std::optional<StoredValue> found = finder.value_of(row);
        REQUIRE(found.has_value() == (expected != objects[row].end()));
        if (found) REQUIRE(std::get<int64_t>(found->data) == std::get<int64_t>(expected->second.data));
      }
    }
  }
}

TEST_CASE("for fields in rising order, a FieldFinder reads each entry about once") {
  Object object;
  for (char name = 'a'; name <= 'z'; ++name) object[std::string(1, name)] = {int64_t{name}};
  const Bytes bytes = stored(object);
  uint32_t at = 0;
  uint32_t last = 0;
  for (char name = 'a'; name <= 'z'; ++name) {
    REQUIRE(find_value(bytes, std::string(1, name), at).has_value());
    CHECK(at == static_cast<uint32_t>(name - 'a') * bytes.size() / 26);  // it stands on this entry
    CHECK(at >= last);
    last = at;
  }
  CHECK_FALSE(find_value(bytes, "zz", at).has_value());
  CHECK(at == bytes.size());
}

TEST_CASE("a value of another type is refused, stored or not") {
  const std::vector<Value> all = {{nullptr}, {true}, {int64_t{1}}, {1.5}, {"x"}, {List{}}, {Object{}}};
  for (const FieldType type : kTypes) {
    for (const Value& value : all) {
      const Bytes bytes = stored({{"f", value}});
      CHECK(accepts(type, *find_from_front(bytes, "f")) == accepts(type, value));
      const auto index = FieldIndex::build(type, 1, [&](uint32_t) { return find_from_front(bytes, "f"); });
      CHECK(index.ok() == accepts(type, value));
      if (!index.ok()) CHECK(index.status().code() == Code::kDamaged);
    }
  }
  CHECK_FALSE(accepts(FieldType::kInt, Value{1.0}));
  CHECK(accepts(FieldType::kFloat, Value{int64_t{1}}));
  CHECK_FALSE(accepts(FieldType::kString, Value{List{}}));
}

TEST_CASE("an error of drain ends the writing of an index at once") {
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kInt, {{{int64_t{1}}}, {{int64_t{2}}}}));
  for (int fail_at = 1; fail_at <= 6; ++fail_at) {  // two keys, two starts, two rows
    int calls = 0;
    ByteWriter out;
    CHECK_CODE(index.write(out, [&](ByteWriter&) { return ++calls == fail_at ? Status(Code::kIoError, "full") : Status(); }), Code::kIoError);
    CHECK(calls == fail_at);
  }
}
