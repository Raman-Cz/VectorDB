// Measures find_rows. Not part of a normal run: test_filter -tc="speed*" --no-skip
#include <algorithm>
#include <chrono>
#include <random>

#include "filter/filter.h"
#include "test_util.h"

using namespace vw;
using namespace vw::filter;

TEST_CASE("speed: find_rows on 1,000,000 rows" * doctest::skip()) {
  constexpr uint32_t kRows = 1'000'000;
  std::mt19937_64 random(1);
  std::vector<Bytes> stored(kRows);
  std::vector<std::optional<Value>> tenants(kRows);
  for (uint32_t row = 0; row < kRows; ++row) {
    tenants[row] = Value{"tenant-" + std::to_string(random() % 100)};
    const Object object = {{"lang", {"en"}}, {"source", {"import"}}, {"tenant", *tenants[row]},
                           {"year", {static_cast<int64_t>(1990 + random() % 40)}}};
    ByteWriter out;
    write_object(out, object);
    stored[row] = out.take();
  }
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kString, tenants));
  const auto read = [&](uint32_t row) { return ByteSpan(stored[row]); };
  const auto measure = [&](const char* name, const Filter& filter, const std::map<std::string, const FieldIndex*>& indexes) {
    std::vector<double> times;
    uint32_t matches = 0;
    for (int run = 0; run < 15; ++run) {
      const auto start = std::chrono::steady_clock::now();
      matches = test::must(find_rows(filter, kRows, indexes, read, [] { return false; })).rows.count();
      times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    std::sort(times.begin(), times.end());
    MESSAGE(std::string(name), ": median ", times[7], " ms, best ", times[0], " ms, worst ", times[14], " ms, ", matches, " rows");
  };
  const Filter tenant = {Op::kEq, "tenant", {{"tenant-7"}}, {}};
  const Filter year = {Op::kGte, "year", {{2020}}, {}};
  measure("one indexed field, eq", tenant, {{"tenant", &index}});
  measure("the same field without an index", tenant, {});
  measure("one field without an index, gte", year, {});
  measure("indexed and unindexed in one 'and'", {Op::kAnd, "", {}, {year, tenant}}, {{"tenant", &index}});
}

// From the independent review: legal requests that once took seconds.
namespace {

const auto kGoOn = [] { return false; };

Value str(std::string s) { return {std::move(s)}; }
Value num(int64_t i) { return {i}; }
Value null() { return {nullptr}; }
Value list(List l) { return {std::move(l)}; }

Filter leaf(Op op, std::string field, std::vector<Value> values) {
  Filter f;
  f.op = op;
  f.field = std::move(field);
  f.values = std::move(values);
  return f;
}
Filter group(Op op, std::vector<Filter> children) {
  Filter f;
  f.op = op;
  f.children = std::move(children);
  return f;
}
Bytes stored(const Object& row) {
  ByteWriter out;
  write_object(out, row);
  return out.take();
}

template <class Work>
double ms(const Work& work) {
  const auto start = std::chrono::steady_clock::now();
  work();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

TEST_CASE("speed: large filters" * doctest::skip()) {
  const auto rows_with = [](uint32_t n, const auto& make) {
    std::vector<Bytes> rows;
    for (uint32_t i = 0; i < n; ++i) rows.push_back(stored(make(i)));
    return rows;
  };
  const auto time_rows = [&](const std::string& name, const std::vector<Bytes>& rows, const Filter& f) {
    REQUIRE_OK(check_filter(f));
    uint32_t count = 0;
    const double t = ms([&] {
      count = test::must(find_rows(f, static_cast<uint32_t>(rows.size()), {}, [&](uint32_t r) { return ByteSpan(rows[r]); }, kGoOn)).rows.count();
    });
    MESSAGE(name, ", no index, rows ", rows.size(), ": ", t, " ms, matches ", count);
  };
  std::vector<Value> many_ints, many_strings;
  for (int i = 0; i < 10'000; ++i) many_ints.push_back(num(-1 - i));
  for (int i = 0; i < 10'000; ++i) many_strings.push_back(str("tenant-with-a-long-name-" + std::to_string(i)));
  for (const uint32_t n : {10'000U, 100'000U}) {
    const auto rows = rows_with(n, [](uint32_t i) { return Object{{"n", num(i)}, {"t", str("tenant-with-a-long-name-x" + std::to_string(i))}}; });
    time_rows("in with 10,000 integers", rows, leaf(Op::kIn, "n", many_ints));
    time_rows("in with 10,000 strings", rows, leaf(Op::kIn, "t", many_strings));
    std::vector<Filter> parts(1'023, leaf(Op::kLt, "t", {str("a")}));
    time_rows("or with 1,024 parts", rows, group(Op::kOr, parts));
  }
  // One row at the size limit whose list has a million small items.
  for (const uint32_t n : {1U, 2U}) {
    const auto rows = rows_with(n, [](uint32_t) { return Object{{"l", list(List(1'048'000, null()))}}; });
    std::vector<Filter> parts(1'023, leaf(Op::kContains, "l", {num(1)}));
    time_rows("or of 1,023 contains, one list of 1,048,000 items in each row", rows, group(Op::kOr, parts));
  }
  for (const uint32_t n : {100'000U, 1'000'000U}) {
    const std::vector<std::optional<Value>> same(n, num(7));
    const FieldIndex index = test::must(FieldIndex::build(FieldType::kInt, same));
    const auto none = [](uint32_t) { return ByteSpan(); };
    const auto time_index = [&](const std::string& name, const Filter& f) {
      REQUIRE_OK(check_filter(f));
      const double t = ms([&] { CHECK(test::must(find_rows(f, n, {{"i", &index}}, none, kGoOn)).rows.size() == n); });
      MESSAGE(name, ", index, rows ", n, ": ", t, " ms");
    };
    time_index("eq", leaf(Op::kEq, "i", {num(7)}));
    time_index("in with the same value 100 times", leaf(Op::kIn, "i", std::vector<Value>(100, num(7))));
    time_index("in with the same value 1,000 times", leaf(Op::kIn, "i", std::vector<Value>(1'000, num(7))));
    if (n == 100'000) time_index("in with the same value 10,000 times", leaf(Op::kIn, "i", std::vector<Value>(10'000, num(7))));
    std::vector<Filter> parts(1'023, leaf(Op::kGte, "i", {num(0)}));
    time_index("and of 1,023 gte", group(Op::kAnd, parts));
  }
}

TEST_CASE("speed: one request on 1,000,000 rows" * doctest::skip()) {
  constexpr uint32_t kRows = 1'000'000;
  std::vector<Bytes> rows;
  for (uint32_t i = 0; i < kRows; ++i) rows.push_back(stored({{"n", num(i)}}));
  std::vector<Value> many;
  for (int i = 0; i < 10'000; ++i) many.push_back(num(-1 - i));
  const Filter wide = leaf(Op::kIn, "n", many);
  REQUIRE_OK(check_filter(wide));
  MESSAGE("in with 10,000 integers, no index: ",
          ms([&] { CHECK(test::must(find_rows(wide, kRows, {}, [&](uint32_t r) { return ByteSpan(rows[r]); }, kGoOn)).rows.count() == 0); }), " ms");
  const std::vector<std::optional<Value>> same(kRows, num(7));
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kInt, same));
  const Filter copies = leaf(Op::kIn, "i", std::vector<Value>(10'000, num(7)));
  REQUIRE_OK(check_filter(copies));
  MESSAGE("in with one value 10,000 times, index: ",
          ms([&] { CHECK(test::must(find_rows(copies, kRows, {{"i", &index}}, [](uint32_t) { return ByteSpan(); }, kGoOn)).rows.count() == kRows); }), " ms");
}

TEST_CASE("speed: the longest time between two stop questions" * doctest::skip()) {
  const auto longest_gap = [](const std::string& name, const Filter& f, uint32_t n, const std::map<std::string, const FieldIndex*>& indexes,
                              const std::function<ByteSpan(uint32_t)>& read) {
    REQUIRE_OK(check_filter(f));
    auto last = std::chrono::steady_clock::now();
    double longest = 0;
    uint64_t asked = 0;
    const auto gap = [&] {
      const auto now = std::chrono::steady_clock::now();
      longest = std::max(longest, std::chrono::duration<double, std::milli>(now - last).count());
      last = now;
      return ++asked == 100'000;  // enough of the long searches
    };
    static_cast<void>(test::must(find_rows(f, n, indexes, read, gap)));
    gap();
    MESSAGE(name, ": longest ", longest, " ms, questions ", asked);
  };
  // `in` with 64 MiB of strings that differ only at the end.
  std::vector<Value> long_strings;
  for (int i = 0; i < 10'000; ++i) long_strings.push_back(str(std::string(6'600, 'x') + std::to_string(i * 7919 % 10'000)));
  const Bytes long_text = stored({{"s", str(std::string(1'000'000, 'x'))}});
  longest_gap("in with 10,000 strings of 6,600 bytes", leaf(Op::kIn, "s", long_strings), 10'000, {}, [&](uint32_t) { return ByteSpan(long_text); });
  std::vector<Value> few_strings;
  for (int i = 0; i < 64; ++i) few_strings.push_back(str(std::string(1'000'000, 'x') + std::to_string(i * 37 % 64)));
  longest_gap("in with 64 strings of 1,000,000 bytes", leaf(Op::kIn, "s", few_strings), 10'000, {}, [&](uint32_t) { return ByteSpan(long_text); });
  const Bytes nulls = stored({{"l", list(List(1'048'000, null()))}});
  longest_gap("1,023 contains, 1,048,000 items", group(Op::kOr, std::vector<Filter>(1'023, leaf(Op::kContains, "l", {num(1)}))), 1, {},
              [&](uint32_t) { return ByteSpan(nulls); });
  Object wide;
  std::vector<Filter> each_field;
  for (int i = 0; i < 60'000; ++i) wide["k" + std::to_string(i)] = null();
  for (int i = 0; i < 1'023; ++i) each_field.push_back(leaf(Op::kEq, "k" + std::to_string(i * 58), {num(1)}));
  const Bytes many_fields = stored(wide);
  longest_gap("1,023 fields of a row with 60,000", group(Op::kOr, each_field), 100, {}, [&](uint32_t) { return ByteSpan(many_fields); });
  constexpr uint32_t kRows = 1'000'000;
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kInt, std::vector<std::optional<Value>>(kRows, num(7))));
  std::vector<Filter> parts(500, leaf(Op::kGte, "i", {num(0)}));
  parts.insert(parts.end(), 500, leaf(Op::kEq, "n", {num(1)}));
  const Bytes small = stored({{"n", num(2)}});
  longest_gap("500 parts with an index and 500 without", group(Op::kAnd, parts), kRows, {{"i", &index}}, [&](uint32_t) { return ByteSpan(small); });
  longest_gap("the same under or", group(Op::kOr, parts), kRows, {{"i", &index}}, [&](uint32_t) { return ByteSpan(small); });
}
