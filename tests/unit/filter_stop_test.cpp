// A search that is stopped: it ends soon, and it never returns a row that it did not check.
#include <map>
#include <random>

#include "filter/filter.h"
#include "test_util.h"

using namespace vw;
using namespace vw::filter;

namespace {

Bytes stored(const Object& object) {
  ByteWriter out;
  write_object(out, object);
  return out.take();
}

// Says stop at question number `stop_at` (from 0) and counts all questions.
struct Asker {
  uint64_t stop_at = UINT64_MAX;
  uint64_t asked = 0;
  std::function<bool()> function() {
    return [this] { return asked++ >= stop_at; };
  }
};

const std::vector<std::string> kFields = {"a", "b", "c"};  // each has an index in some searches

Filter random_filter(std::mt19937_64& random, int depth) {
  const uint64_t kind = depth == 0 ? 3 : random() % 5;
  if (kind == 0) return {Op::kNot, "", {}, {random_filter(random, depth - 1)}};
  if (kind <= 2) {
    Filter group = {kind == 1 ? Op::kAnd : Op::kOr, "", {}, {}};
    for (uint64_t i = 1 + random() % 3; i > 0; --i) group.children.push_back(random_filter(random, depth - 1));
    return group;
  }
  Filter rule = {static_cast<Op>(random() % 9), kFields[random() % kFields.size()], {}, {}};
  if (rule.op == Op::kExists) return rule;
  for (uint64_t i = rule.op == Op::kIn ? 1 + random() % 5 : 1; i > 0; --i) {
    rule.values.push_back({static_cast<int64_t>(random() % 6)});
  }
  return rule;
}

}  // namespace

TEST_CASE("a stopped search returns only rows that match, for every filter and every moment") {
  const uint64_t seed = test::seed_or(20261223);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  constexpr uint32_t kRows = 130;
  // Large rows, so that a question comes after every second or third row.
  const std::string padding(25'000, 'p');
  uint64_t cut_searches = 0;
  uint64_t partial_answers = 0;
  for (int round = 0; round < 6; ++round) {
    std::vector<Object> objects(kRows);
    std::vector<Bytes> bytes;
    std::vector<FieldIndex> built;
    for (Object& object : objects) {
      for (const std::string& field : kFields) {
        if (random() % 4 != 0) object[field] = Value{static_cast<int64_t>(random() % 6)};
      }
      object["padding"] = {padding};
      bytes.push_back(stored(object));
    }
    for (const std::string& field : kFields) {
      std::vector<std::optional<Value>> values;
      for (const Object& object : objects) {
        const auto entry = object.find(field);
        values.push_back(entry == object.end() ? std::nullopt : std::optional(entry->second));
      }
      built.push_back(test::must(FieldIndex::build(FieldType::kInt, values)));
    }
    const auto read = [&](uint32_t row) { return ByteSpan(bytes[row]); };
    for (int i = 0; i < 25; ++i) {
      const Filter filter = random_filter(random, 3);
      REQUIRE_OK(check_filter(filter));
      Bitmap expected(kRows);
      for (uint32_t row = 0; row < kRows; ++row) {
        if (matches(filter, objects[row])) expected.set(row);
      }
      std::map<std::string, const FieldIndex*> indexes;
      const uint64_t choice = random();
      for (size_t f = 0; f < kFields.size(); ++f) {
        if ((choice >> f & 1) != 0) indexes[kFields[f]] = &built[f];
      }
      Asker all;
      const FoundRows complete = test::must(find_rows(filter, kRows, indexes, read, all.function()));
      REQUIRE_FALSE(complete.stopped);
      REQUIRE(complete.rows == expected);
      REQUIRE(all.asked > 0);
      for (uint64_t stop_at = 0; stop_at < all.asked; ++stop_at) {
        Asker asker = {stop_at};
        const FoundRows found = test::must(find_rows(filter, kRows, indexes, read, asker.function()));
        REQUIRE(found.stopped);
        REQUIRE(asker.asked == stop_at + 1);  // not asked again after the first yes
        Bitmap wrong = expected;
        wrong.flip();
        wrong &= found.rows;
        REQUIRE_MESSAGE(wrong.count() == 0, "stop at question ", stop_at);
        ++cut_searches;
        if (found.rows.count() > 0) ++partial_answers;
      }
    }
  }
  CHECK(cut_searches > 1000);
  CHECK(partial_answers > 100);  // the rows that were checked are not thrown away
}

TEST_CASE("a row that was not checked does not pass through a not") {
  const std::vector<Bytes> rows(100, stored({{"a", {1}}, {"padding", {std::string(40'000, 'p')}}}));
  const auto read = [&](uint32_t row) { return ByteSpan(rows[row]); };
  const Filter is_one = {Op::kEq, "a", {{1}}, {}};
  const Filter is_two = {Op::kEq, "a", {{2}}, {}};
  const auto stopped_after = [&](const Filter& filter, uint64_t stop_at) {
    Asker asker = {stop_at};
    const FoundRows found = test::must(find_rows(filter, 100, {}, read, asker.function()));
    CHECK(found.stopped);
    return found.rows.count();
  };
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kInt, std::vector<std::optional<Value>>(100, Value{1})));
  const Filter indexed = {Op::kEq, "i", {{1}}, {}};
  for (uint64_t stop_at : {0U, 1U, 5U, 20U}) {
    CHECK(stopped_after({Op::kNot, "", {}, {is_one}}, stop_at) == 0);
    CHECK(stopped_after({Op::kNot, "", {}, {is_two}}, stop_at) < 100);
    // An index answers one part of the group, so the group is not read row by row as a whole.
    Asker asker = {stop_at};
    const Filter mixed = {Op::kNot, "", {}, {{Op::kAnd, "", {}, {indexed, is_one}}}};
    const FoundRows found = test::must(find_rows(mixed, 100, {{"i", &index}}, read, asker.function()));
    CHECK(found.stopped);
    CHECK(found.rows.count() == 0);
  }
}

TEST_CASE("a search can stop inside one large row") {
  // 20 rules that each look at 1,000,000 items. A search that does not stop ends after seconds, also
  // under the memory checker.
  const Bytes row = stored({{"l", {List(1'000'000, Value{nullptr})}}});
  const Filter filter = {Op::kOr, "", {}, std::vector<Filter>(20, {Op::kContains, "l", {{1}}, {}})};
  REQUIRE_OK(check_filter(filter));
  uint32_t reads = 0;
  const auto read = [&](uint32_t) {
    ++reads;
    return ByteSpan(row);
  };
  Asker asker = {40};
  const FoundRows found = test::must(find_rows(filter, 2, {}, read, asker.function()));
  CHECK(found.stopped);
  CHECK(found.rows.count() == 0);
  CHECK(asker.asked == 41);
  CHECK(reads == 1);
  // Also between the items that one rule looks at.
  Asker counter;
  static_cast<void>(test::must(find_rows(filter.children[0], 1, {}, read, counter.function())));
  CHECK(counter.asked > 10);
}

TEST_CASE("a search asks before each use of an index and before each part that reads rows") {
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kInt, std::vector<std::optional<Value>>(10, Value{1})));
  const Bytes row = stored({{"a", {1}}});
  const Filter indexed = {Op::kGte, "i", {{1}}, {}};
  const Filter unindexed = {Op::kEq, "a", {{2}}, {}};
  Filter filter = {Op::kAnd, "", {}, std::vector<Filter>(500, indexed)};
  filter.children.insert(filter.children.end(), 500, unindexed);  // no row is left after the first one
  Asker asker;
  const auto read = [&](uint32_t) { return ByteSpan(row); };
  const FoundRows found = test::must(find_rows(filter, 10, {{"i", &index}}, read, asker.function()));
  CHECK(found.rows.count() == 0);
  CHECK(asker.asked >= 1000);
}

TEST_CASE("an index adds the rows of a repeated value once") {
  // 10,000 copies on 1,000,000 equal rows once took 4.6 s. Each value costs a fixed number of
  // steps, so the number of questions shows the work without a clock.
  constexpr uint32_t kRows = 1000;
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kInt, std::vector<std::optional<Value>>(kRows, Value{7})));
  const auto questions = [&](const std::vector<Value>& values) {
    Asker asker;
    const Filter filter = {Op::kIn, "i", values, {}};
    const auto read = [](uint32_t) { return ByteSpan(); };
    CHECK(test::must(find_rows(filter, kRows, {{"i", &index}}, read, asker.function())).rows.count() == kRows);
    return asker.asked;
  };
  std::vector<Value> different(10'000);
  for (size_t i = 0; i < different.size(); ++i) different[i] = {static_cast<int64_t>(i)};
  std::vector<Value> copies(10'000, Value{7});
  for (size_t i = 0; i < copies.size(); i += 2) copies[i] = {7.0};  // equal to the integer
  CHECK(questions(copies) + 30 < questions(different));
}
