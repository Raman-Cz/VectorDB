// The filter rules of API.md section 6 and of section 3 of plan-b-search.md, one check for each row.
// Every check runs in each way that can answer it: matches, matches_stored, find_rows and the index.
#include <cmath>
#include <limits>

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

constexpr int64_t kSmallest = std::numeric_limits<int64_t>::min();
constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();
constexpr double kHugeFloat = std::numeric_limits<double>::max();
constexpr int64_t kAbove53 = (int64_t{1} << 53) + 1;  // no float has this value

Filter rule(Op op, std::string field, std::vector<Value> values) { return {op, std::move(field), std::move(values), {}}; }
Filter group(Op op, std::vector<Filter> children) { return {op, "", {}, std::move(children)}; }

Bytes stored(const Object& object) {
  ByteWriter out;
  write_object(out, object);
  return out.take();
}

// The answer of matches(), after a check that all other ways agree.
bool holds(const Filter& filter, const Object& object) {
  REQUIRE_OK(check_metadata(object));
  REQUIRE_OK(check_filter(filter));
  const Bytes bytes = stored(object);
  const bool expected = matches(filter, object);
  CHECK(matches_stored(filter, bytes) == expected);
  const auto read = [&](uint32_t) { return ByteSpan(bytes); };
  CHECK(rows_of(filter, 1, {}, read).test(0) == expected);
  for (FieldType type : {FieldType::kString, FieldType::kInt, FieldType::kFloat, FieldType::kBool}) {
    std::map<std::string, FieldIndex> indexes;
    for (const std::string& field : fields_of(filter)) {
      const auto entry = object.find(field);
      if (entry != object.end() && !accepts(type, entry->second)) continue;
      indexes.emplace(field, index_of(type, {entry == object.end() ? std::nullopt : std::optional(entry->second)}));
    }
    std::map<std::string, const FieldIndex*> pointers;
    for (const auto& [field, index] : indexes) pointers[field] = &index;
    CHECK_MESSAGE(rows_of(filter, 1, pointers, read).test(0) == expected, field_type_name(type));
  }
  return expected;
}

bool a_is(Op op, const Value& wanted, const Value& value) { return holds(rule(op, "a", {wanted}), {{"a", value}}); }

}  // namespace

TEST_CASE("eq needs an existing field, the same type and an equal value") {
  CHECK(a_is(Op::kEq, {1}, {1}));
  CHECK(a_is(Op::kEq, {"x"}, {"x"}));
  CHECK_FALSE(a_is(Op::kEq, {1}, {2}));
  CHECK_FALSE(a_is(Op::kEq, {1}, {"1"}));
  CHECK_FALSE(holds(rule(Op::kEq, "a", {{1}}), {}));
  CHECK_FALSE(holds(rule(Op::kEq, "a", {{1}}), {{"b", {1}}}));
}

TEST_CASE("ne is exactly not eq, also for a missing field and another type") {
  CHECK_FALSE(a_is(Op::kNe, {1}, {1}));
  CHECK(a_is(Op::kNe, {1}, {2}));
  CHECK(a_is(Op::kNe, {1}, {"1"}));
  CHECK(a_is(Op::kNe, {1}, {nullptr}));
  CHECK(holds(rule(Op::kNe, "a", {{1}}), {}));
  CHECK(holds(rule(Op::kNe, "a", {{nullptr}}), {}));
  CHECK(holds(group(Op::kNot, {rule(Op::kEq, "a", {{1}})}), {}));
}

TEST_CASE("true and false are not numbers") {
  CHECK_FALSE(a_is(Op::kEq, {1}, {true}));
  CHECK_FALSE(a_is(Op::kEq, {true}, {1}));
  CHECK_FALSE(a_is(Op::kEq, {0.0}, {false}));
  CHECK(a_is(Op::kEq, {true}, {true}));
  CHECK_FALSE(a_is(Op::kEq, {true}, {false}));
  CHECK_FALSE(a_is(Op::kGte, {0}, {true}));
  CHECK_FALSE(a_is(Op::kLt, {true}, {false}));
}

TEST_CASE("in is true if one of the values is equal") {
  CHECK(holds(rule(Op::kIn, "a", {{1}, {"x"}, {nullptr}}), {{"a", {"x"}}}));
  CHECK(holds(rule(Op::kIn, "a", {{1}, {"x"}, {nullptr}}), {{"a", {nullptr}}}));
  CHECK_FALSE(holds(rule(Op::kIn, "a", {{1}, {"x"}, {nullptr}}), {{"a", {2}}}));
  CHECK_FALSE(holds(rule(Op::kIn, "a", {{1}, {"x"}, {nullptr}}), {}));
}

TEST_CASE("order rules hold between two numbers or two strings only") {
  const Value two = {2};
  CHECK(a_is(Op::kLt, two, {1.5}));
  CHECK_FALSE(a_is(Op::kLt, two, {2.0}));
  CHECK(a_is(Op::kLte, two, {2.0}));
  CHECK(a_is(Op::kGt, two, {2.5}));
  CHECK_FALSE(a_is(Op::kGt, two, {2}));
  CHECK(a_is(Op::kGte, two, {2}));
  CHECK_FALSE(a_is(Op::kGte, two, {1}));
  for (Op op : {Op::kLt, Op::kLte, Op::kGt, Op::kGte}) {
    CHECK_FALSE(a_is(op, two, {"1"}));
    CHECK_FALSE(a_is(op, two, {nullptr}));
    CHECK_FALSE(a_is(op, {nullptr}, {nullptr}));
    CHECK_FALSE(a_is(op, {true}, {false}));
    CHECK_FALSE(a_is(op, {List{{2}}}, {List{{1}}}));
    CHECK_FALSE(a_is(op, {Object{}}, {Object{}}));
    CHECK_FALSE(holds(rule(op, "a", {two}), {}));
  }
}

TEST_CASE("strings compare by bytes, without language rules") {
  CHECK(a_is(Op::kLt, {"a"}, {"Z"}));
  CHECK(a_is(Op::kGt, {"z"}, {"é"}));
  CHECK(a_is(Op::kGt, {"\x7F"}, {"\xC2\x80"}));  // bytes are unsigned
  CHECK(a_is(Op::kGt, {"a"}, {"aa"}));
  CHECK(a_is(Op::kGt, {""}, {std::string(1, '\0')}));
  CHECK_FALSE(a_is(Op::kEq, {"\u00E9"}, {"e\u0301"}));  // no normalization
}

TEST_CASE("exists is false for a missing field and for null") {
  CHECK(holds(rule(Op::kExists, "a", {}), {{"a", {false}}}));
  CHECK(holds(rule(Op::kExists, "a", {}), {{"a", {List{}}}}));
  CHECK_FALSE(holds(rule(Op::kExists, "a", {}), {{"a", {nullptr}}}));
  CHECK_FALSE(holds(rule(Op::kExists, "a", {}), {}));
}

TEST_CASE("a missing field is not null") {
  CHECK(a_is(Op::kEq, {nullptr}, {nullptr}));
  CHECK_FALSE(a_is(Op::kEq, {nullptr}, {0}));
  CHECK_FALSE(holds(rule(Op::kEq, "a", {{nullptr}}), {}));
  CHECK_FALSE(a_is(Op::kNe, {nullptr}, {nullptr}));
}

TEST_CASE("contains looks at the items of a list, and only of a list") {
  const Value tags = {List{{"x"}, {1}, {nullptr}, {List{{2}}}}};
  CHECK(a_is(Op::kContains, {"x"}, tags));
  CHECK(a_is(Op::kContains, {1.0}, tags));
  CHECK(a_is(Op::kContains, {nullptr}, tags));
  CHECK(a_is(Op::kContains, {List{{2.0}}}, tags));
  CHECK_FALSE(a_is(Op::kContains, {2}, tags));
  CHECK_FALSE(a_is(Op::kContains, {"b"}, {"abc"}));
  CHECK_FALSE(a_is(Op::kContains, {"abc"}, {"abc"}));
  CHECK_FALSE(a_is(Op::kContains, {"x"}, {Object{{"x", {"x"}}}}));
  CHECK_FALSE(a_is(Op::kContains, {"x"}, {List{}}));
  CHECK_FALSE(holds(rule(Op::kContains, "a", {{"x"}}), {}));
}

TEST_CASE("eq and in compare the whole list, not its items") {
  CHECK_FALSE(a_is(Op::kEq, {"x"}, {List{{"x"}}}));
  CHECK_FALSE(a_is(Op::kIn, {"x"}, {List{{"x"}}}));
  CHECK(a_is(Op::kNe, {"x"}, {List{{"x"}}}));
  CHECK(a_is(Op::kEq, {List{{"x"}}}, {List{{"x"}}}));
}

TEST_CASE("lists are equal in order, objects in any order, numbers by value at each depth") {
  CHECK(a_is(Op::kEq, {List{{1}, {-0.0}}}, {List{{1.0}, {0}}}));
  CHECK_FALSE(a_is(Op::kEq, {List{{1}, {2}}}, {List{{2}, {1}}}));
  CHECK_FALSE(a_is(Op::kEq, {List{{1}, {2}}}, {List{{1}}}));
  CHECK_FALSE(a_is(Op::kEq, {List{{1}}}, {List{{1}, {2}}}));
  CHECK_FALSE(a_is(Op::kEq, {List{{List{}}}}, {List{{Object{}}}}));
  CHECK(a_is(Op::kEq, {Object{{"x", {1}}, {"y", {2}}}}, {Object{{"y", {2.0}}, {"x", {1.0}}}}));
  CHECK_FALSE(a_is(Op::kEq, {Object{{"x", {1}}, {"y", {2}}}}, {Object{{"x", {1}}}}));
  CHECK_FALSE(a_is(Op::kEq, {Object{{"x", {1}}}}, {Object{{"x", {1}}, {"y", {2}}}}));
  CHECK_FALSE(a_is(Op::kEq, {Object{{"x", {1}}}}, {Object{{"y", {1}}}}));
  CHECK_FALSE(a_is(Op::kEq, {Object{{"x", {nullptr}}}}, {Object{}}));
}

TEST_CASE("a field name is a top-level key, also when it holds a dot") {
  CHECK(holds(rule(Op::kEq, "a.b", {{1}}), {{"a.b", {1}}}));
  CHECK_FALSE(holds(rule(Op::kEq, "a.b", {{1}}), {{"a", {Object{{"b", {1}}}}}}));
}

TEST_CASE("and, or and not have two values, never a third") {
  const Filter yes = rule(Op::kEq, "a", {{1}});
  const Filter no = rule(Op::kEq, "missing", {{1}});
  const Object object = {{"a", {1}}};
  CHECK(holds(group(Op::kAnd, {yes, yes}), object));
  CHECK_FALSE(holds(group(Op::kAnd, {yes, no}), object));
  CHECK(holds(group(Op::kOr, {no, yes}), object));
  CHECK_FALSE(holds(group(Op::kOr, {no, no}), object));
  CHECK(holds(group(Op::kNot, {no}), object));
  CHECK_FALSE(holds(group(Op::kNot, {yes}), object));
  CHECK(holds(group(Op::kNot, {group(Op::kAnd, {yes, no})}), object));
  CHECK(holds(group(Op::kNot, {rule(Op::kLt, "missing", {{1}})}), object));
}

TEST_CASE("integers and floats compare by exact value") {
  const double two53 = 0x1p53;
  CHECK(a_is(Op::kEq, {1}, {1.0}));
  CHECK(a_is(Op::kEq, {-0.0}, {0}));
  CHECK(a_is(Op::kEq, {-0.0}, {0.0}));
  CHECK_FALSE(a_is(Op::kLt, {0.0}, {-0.0}));
  CHECK_FALSE(a_is(Op::kEq, {two53}, {kAbove53}));
  CHECK_FALSE(a_is(Op::kEq, {kAbove53}, {two53}));
  CHECK(a_is(Op::kGt, {two53}, {kAbove53}));
  CHECK(a_is(Op::kLt, {kAbove53}, {two53}));
  CHECK(a_is(Op::kEq, {two53 + 2}, {kAbove53 + 1}));
  CHECK(a_is(Op::kEq, {-0x1p63}, {kSmallest}));
  CHECK_FALSE(a_is(Op::kEq, {0x1p63}, {kLargest}));
  CHECK(a_is(Op::kLt, {0x1p63}, {kLargest}));
  CHECK(a_is(Op::kLt, {kHugeFloat}, {kLargest}));
  CHECK(a_is(Op::kGt, {-kHugeFloat}, {kSmallest}));
  CHECK(a_is(Op::kLt, {5e-324}, {0}));
  CHECK(a_is(Op::kGt, {-1}, {-0.5}));
  CHECK(a_is(Op::kLt, {-1}, {-1.5}));
  CHECK_FALSE(a_is(Op::kEq, {kLargest}, {kLargest - 1}));
}

TEST_CASE("the exact number order equals an order that uses 128-bit integers") {
  __extension__ typedef __int128 Wide;
  const auto exact = [](int64_t a, double b) {
    if (std::fabs(b) >= 0x1p64) return b > 0 ? -1 : 1;
    int exponent = 0;
    const auto digits = static_cast<int64_t>(std::ldexp(std::frexp(b, &exponent), 53));
    exponent -= 53;  // b = digits * 2^exponent
    Wide left = a;
    Wide right = digits;
    if (exponent >= 0) right *= Wide{1} << exponent;
    if (exponent < 0 && exponent >= -63) left *= Wide{1} << -exponent;
    if (exponent < -63 && a != 0) right = 0;  // |b| < 2^-10, so the sign of a decides
    return left < right ? -1 : left > right ? 1 : 0;
  };
  std::vector<int64_t> ints = {0, 1, -1, kSmallest, kSmallest + 1, kLargest, kLargest - 1};
  std::vector<double> floats = {0.0, -0.0, 0.5, -0.5, 5e-324, kHugeFloat, -kHugeFloat, 0x1p64, -0x1p64};
  for (int bit = 1; bit < 63; ++bit) {
    for (int64_t near = -2; near <= 2; ++near) {
      ints.push_back((int64_t{1} << bit) + near);
      ints.push_back(-(int64_t{1} << bit) + near);
    }
    for (double sign : {1.0, -1.0}) {
      const double power = sign * std::ldexp(1.0, bit);
      floats.insert(floats.end(), {power, std::nextafter(power, 0.0), std::nextafter(power, power * 2), power + 0.5});
    }
  }
  floats.insert(floats.end(), {0x1p63, std::nextafter(0x1p63, 0.0), -0x1p63, std::nextafter(-0x1p63, -0x1p64)});
  for (int64_t a : ints) {
    for (double b : floats) {
      REQUIRE_MESSAGE(compare({a}, {b}) == exact(a, b), a, " and ", b);
      REQUIRE(compare({b}, {a}) == -exact(a, b));
      REQUIRE(equal({a}, {b}) == (exact(a, b) == 0));
    }
  }
}

TEST_CASE("a filter with a wrong shape is refused") {
  const Filter good = rule(Op::kEq, "a", {{1}});
  CHECK(check_filter(good).ok());
  for (const Filter& bad : {group(Op::kAnd, {}), group(Op::kOr, {}), group(Op::kNot, {}), group(Op::kNot, {good, good}),
                            rule(Op::kIn, "a", {}), rule(Op::kEq, "a", {}), rule(Op::kEq, "a", {{1}, {2}}),
                            rule(Op::kExists, "a", {{1}}), Filter{Op::kAnd, "a", {}, {good}},
                            Filter{Op::kNot, "", {{1}}, {good}}, Filter{Op::kEq, "a", {{1}}, {good}},
                            rule(static_cast<Op>(200), "a", {{1}}), rule(Op::kEq, "\xFF", {{1}}),
                            rule(Op::kEq, "a", {{"\xC0\x80"}}), rule(Op::kLt, "a", {{INFINITY}}),
                            rule(Op::kEq, "a", {{List{{NAN}}}}), group(Op::kAnd, {good, group(Op::kOr, {})})}) {
    CHECK_CODE(check_filter(bad), Code::kInvalidArgument);
  }
}

TEST_CASE("the filter limits are exact: 16 levels, 1,024 parts, 10,000 values") {
  Filter deep = rule(Op::kExists, "a", {});
  for (int level = 2; level <= 16; ++level) deep = group(Op::kNot, {deep});
  CHECK(check_filter(deep).ok());
  CHECK_CODE(check_filter(group(Op::kNot, {deep})), Code::kTooLarge);

  std::vector<Filter> parts(1023, rule(Op::kExists, "a", {}));
  CHECK(check_filter(group(Op::kOr, parts)).ok());
  parts.push_back(parts.front());
  CHECK_CODE(check_filter(group(Op::kOr, parts)), Code::kTooLarge);

  std::vector<Value> values(10'000, Value{1});
  CHECK(check_filter(rule(Op::kIn, "a", values)).ok());
  CHECK_CODE(check_filter(group(Op::kAnd, {rule(Op::kIn, "a", values), rule(Op::kEq, "a", {{1}})})), Code::kTooLarge);
  values.push_back({1});
  CHECK_CODE(check_filter(rule(Op::kIn, "a", values)), Code::kTooLarge);
  CHECK_CODE(check_filter(rule(Op::kEq, "a", {{List(values.begin(), values.end())}})), Code::kTooLarge);
}

TEST_CASE("fields_of names each field once, in order") {
  const Filter filter = group(Op::kAnd, {rule(Op::kEq, "b", {{1}}), group(Op::kNot, {rule(Op::kExists, "a", {})}),
                                         rule(Op::kLt, "b", {{3}})});
  CHECK(fields_of(filter) == std::vector<std::string>{"a", "b"});
}

TEST_CASE("a declared field accepts its own type and null, and a float field also integers") {
  const std::vector<Value> values = {{nullptr}, {"x"}, {1}, {1.5}, {true}, {List{}}, {Object{}}};
  const std::map<FieldType, std::vector<bool>> expected = {
      {FieldType::kString, {true, true, false, false, false, false, false}},
      {FieldType::kInt, {true, false, true, false, false, false, false}},
      {FieldType::kFloat, {true, false, true, true, false, false, false}},
      {FieldType::kBool, {true, false, false, false, true, false, false}}};
  for (const auto& [type, answers] : expected) {
    for (size_t i = 0; i < values.size(); ++i) CHECK(accepts(type, values[i]) == answers[i]);
  }
  CHECK(std::string(field_type_name(FieldType::kFloat)) == "float");
}
