// Random filters over random objects: matches, matches_stored and find_rows must always agree, for
// every choice of indexed fields.
#include <random>

#include "filter/filter.h"
#include "test_util.h"

using namespace vw;
using namespace vw::filter;

namespace {

// find_rows without a time limit.
Bitmap rows_of(const Filter& filter, uint32_t rows, const std::map<std::string, const FieldIndex*>& indexes,
               const std::function<ByteSpan(uint32_t)>& read) {
  FoundRows found = test::must(find_rows(filter, rows, indexes, read, [] { return false; }));
  CHECK_FALSE(found.stopped);
  return std::move(found.rows);
}

FieldIndex index_of(FieldType type, const std::vector<std::optional<Value>>& values) {
  return test::must(FieldIndex::build(type, values));
}

struct Column {
  std::string name;
  std::optional<FieldType> type;  // empty: not declared, any value is possible
};
const std::vector<Column> kColumns = {{"flag", FieldType::kBool}, {"free", std::nullopt},
                                      {"kind", FieldType::kString}, {"size", FieldType::kFloat},
                                      {"year", FieldType::kInt}};

class Generator {
 public:
  explicit Generator(uint64_t seed) : random_(seed) {}

  uint64_t below(uint64_t limit) { return random_() % limit; }

  // Few different values, so that equal ones are common.
  Value single(std::optional<FieldType> type) {
    static const std::vector<int64_t> ints = {0, 1, 2, -1, (1LL << 53) + 1, 1LL << 53, INT64_MAX, INT64_MIN};
    static const std::vector<double> floats = {0.0, -0.0, 1.0, 1.5, 0x1p53, 0x1p63, -0x1p63, 1e300, -1e300, 5e-324};
    static const std::vector<std::string> strings = {"", "a", "aa", "b", "\u00E9", "Z", std::string(1, '\0'), "1"};
    if (below(8) == 0) return {nullptr};
    const FieldType chosen = type.value_or(static_cast<FieldType>(1 + below(4)));
    switch (chosen) {
      case FieldType::kString: return {strings[below(strings.size())]};
      case FieldType::kInt: return {ints[below(ints.size())]};
      case FieldType::kBool: return {below(2) == 0};
      case FieldType::kFloat: break;
    }
    if (below(2) == 0) return {ints[below(ints.size())]};
    return {floats[below(floats.size())]};
  }

  Value any(int depth) {
    const uint64_t kind = depth == 0 ? 0 : below(6);
    if (kind == 4) {
      List list;
      for (uint64_t i = below(4); i > 0; --i) list.push_back(any(depth - 1));
      return {list};
    }
    if (kind == 5) {
      Object object;
      for (uint64_t i = below(3); i > 0; --i) object[below(2) == 0 ? "x" : "y"] = any(depth - 1);
      return {object};
    }
    return single(std::nullopt);
  }

  Object object() {
    Object result;
    for (const Column& column : kColumns) {
      if (below(4) != 0) result[column.name] = column.type ? single(column.type) : any(3);
    }
    return result;
  }

  Filter filter(int depth) {
    const uint64_t kind = depth == 0 ? 3 : below(6);
    if (kind == 0) return {Op::kNot, "", {}, {filter(depth - 1)}};
    if (kind <= 2) {
      Filter group = {kind == 1 ? Op::kAnd : Op::kOr, "", {}, {}};
      for (uint64_t i = 1 + below(3); i > 0; --i) group.children.push_back(filter(depth - 1));
      return group;
    }
    const uint64_t column = below(kColumns.size() + 1);  // one more: a field that no row has
    Filter rule = {static_cast<Op>(below(9)), column < kColumns.size() ? kColumns[column].name : "nowhere", {}, {}};
    if (rule.op == Op::kExists) return rule;
    for (uint64_t i = rule.op == Op::kIn ? 1 + below(4) : 1; i > 0; --i) {
      const bool fitting = column < kColumns.size() && below(4) != 0;
      rule.values.push_back(fitting ? single(kColumns[column].type) : any(2));
    }
    return rule;
  }

 private:
  std::mt19937_64 random_;
};

struct Table {
  std::vector<Object> objects;
  std::vector<Bytes> stored;
  std::map<std::string, FieldIndex> indexes;  // read back from their stored form
};

Table make_table(Generator& make, uint32_t rows) {
  Table table;
  for (uint32_t row = 0; row < rows; ++row) {
    table.objects.push_back(make.object());
    REQUIRE_OK(check_metadata(table.objects.back()));
    ByteWriter out;
    write_object(out, table.objects.back());
    table.stored.push_back(out.take());
  }
  for (const Column& column : kColumns) {
    if (!column.type) continue;
    std::vector<std::optional<Value>> values;
    for (const Object& object : table.objects) {
      const auto entry = object.find(column.name);
      values.push_back(entry == object.end() ? std::nullopt : std::optional(entry->second));
    }
    ByteWriter out;
    index_of(*column.type, values).write(out);
    table.indexes.emplace(column.name, test::must(FieldIndex::read(out.span(), *column.type, rows)));
  }
  return table;
}

}  // namespace

TEST_CASE("every way to run a random filter gives the answer of matches") {
  const uint64_t seed = test::seed_or(20261222);
  CAPTURE(seed);
  Generator make(seed);
  uint64_t passed = 0;
  uint64_t checked = 0;
  for (int round = 0; round < 40; ++round) {
    const auto rows = static_cast<uint32_t>(1 + make.below(130));  // also sizes around 64 and 128
    const Table table = make_table(make, rows);
    for (int i = 0; i < 40; ++i) {
      const Filter filter = make.filter(4);
      REQUIRE_OK(check_filter(filter));
      Bitmap expected(rows);
      for (uint32_t row = 0; row < rows; ++row) {
        const bool answer = matches(filter, table.objects[row]);
        REQUIRE(matches_stored(filter, table.stored[row]) == answer);
        if (answer) expected.set(row);
      }
      passed += expected.count();
      checked += rows;
      for (uint32_t choice = 0; choice < (1U << table.indexes.size()); ++choice) {
        std::map<std::string, const FieldIndex*> indexes;
        uint32_t number = 0;
        for (const auto& [name, index] : table.indexes) {
          if ((choice >> number++ & 1) != 0) indexes[name] = &index;
        }
        const auto read = [&](uint32_t row) { return ByteSpan(table.stored[row]); };
        const Bitmap found = rows_of(filter, rows, indexes, read);
        REQUIRE_MESSAGE(found == expected, "choice of indexed fields: ", choice);
      }
    }
  }
  // Both answers must be common, or the test above proves little.
  CHECK(passed > checked / 10);
  CHECK(passed < checked * 9 / 10);
}

TEST_CASE("find_rows does not read stored metadata when an index answers alone") {
  const FieldIndex index = index_of(FieldType::kInt, {{{1}}, std::nullopt, {{nullptr}}, {{2}}});
  uint32_t reads = 0;
  const auto read = [&](uint32_t) {
    ++reads;
    return ByteSpan();
  };
  const Filter not_one = {Op::kNe, "year", {{1}}, {}};
  const Filter two = {Op::kEq, "year", {{2}}, {}};
  CHECK(rows_of(not_one, 4, {{"year", &index}}, read).count() == 3);
  CHECK(rows_of({Op::kNot, "", {}, {two}}, 4, {{"year", &index}}, read).count() == 3);
  CHECK(reads == 0);
  // An `and` reads only the rows that the index left over, in whatever order the parts stand.
  const Filter unindexed = {Op::kNe, "other", {{1}}, {}};
  CHECK(rows_of({Op::kAnd, "", {}, {unindexed, two}}, 4, {{"year", &index}}, read).count() == 1);
  CHECK(reads == 1);
}

TEST_CASE("find_rows works for a table without rows") {
  const FieldIndex index = index_of(FieldType::kInt, {});
  const auto read = [](uint32_t) { return ByteSpan(); };
  CHECK(rows_of({Op::kNe, "a", {{1}}, {}}, 0, {{"a", &index}}, read).count() == 0);
  CHECK(rows_of({Op::kNe, "b", {{1}}, {}}, 0, {{"a", &index}}, read).count() == 0);
}

TEST_CASE("find_rows refuses an index that was made for another number of rows") {
  const auto values_for = [](uint32_t rows) { return std::vector<std::optional<Value>>(rows, Value{1}); };
  const Filter rule = {Op::kEq, "a", {{1}}, {}};
  const auto read = [](uint32_t) { return ByteSpan(); };
  const auto go_on = [] { return false; };
  for (uint32_t rows : {1U, 64U, 65U, 128U}) {  // one row more can need one more word of the bitmap
    for (uint32_t index_rows : {rows - 1, rows, rows + 1}) {
      const FieldIndex built = index_of(FieldType::kInt, values_for(index_rows));
      ByteWriter out;
      built.write(out);
      const FieldIndex from_bytes = test::must(FieldIndex::read(out.span(), FieldType::kInt, index_rows));
      for (const FieldIndex* index : {&built, &from_bytes}) {
        CHECK(index->row_count() == index_rows);
        const Result<FoundRows> found = find_rows(rule, rows, {{"a", index}}, read, go_on);
        CHECK(found.ok() == (index_rows == rows));
        if (found.ok()) CHECK(found->rows.count() == rows);
        if (!found.ok()) CHECK(found.status().code() == Code::kInvalidArgument);
      }
      // Also refused when the filter does not use this index.
      const Result<FoundRows> other = find_rows({Op::kNe, "b", {{1}}, {}}, rows, {{"a", &built}}, read, go_on);
      CHECK(other.ok() == (index_rows == rows));
    }
  }
  CHECK_CODE(find_rows(rule, 1, {{"a", nullptr}}, read, go_on).status(), Code::kInvalidArgument);
}
