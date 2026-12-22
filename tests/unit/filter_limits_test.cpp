// What the filter module refuses: wrong shapes, numbers, texts and sizes. An independent reviewer
// wrote the expectations from docs/API.md and filter.h, before he read any .cpp file. Keep them
// independent.
#include <limits>
#include <map>

#include "filter/filter.h"
#include "test_util.h"

namespace {

using namespace vw;
using namespace vw::filter;

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
const auto kGoOn = [] { return false; };

Value str(std::string s) { return {std::move(s)}; }
Value num(int64_t i) { return {i}; }
Value real(double d) { return {d}; }
Value yes(bool b) { return {b}; }
Value null() { return {nullptr}; }
Value list(List l) { return {std::move(l)}; }
Value object(Object o) { return {std::move(o)}; }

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

}  // namespace

TEST_CASE("review: numbers that are not finite and broken UTF-8 are refused at every depth") {
  for (const double bad : {kNan, -kNan, kInf, -kInf}) {
    for (const Value& v : {real(bad), list({real(bad)}), object({{"a", list({num(1), real(bad)})}})}) {
      CHECK_CODE(check_metadata({{"x", v}}), Code::kInvalidArgument);
      for (const Op op : {Op::kEq, Op::kNe, Op::kIn, Op::kLt, Op::kLte, Op::kGt, Op::kGte, Op::kContains}) {
        CHECK_CODE(check_filter(leaf(op, "x", {v})), Code::kInvalidArgument);
      }
      CHECK_CODE(check_filter(group(Op::kNot, {leaf(Op::kEq, "x", {v})})), Code::kInvalidArgument);
    }
  }
  for (const std::string bad : {"\xFF", "\xC0\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80", "a\xE2\x82", "\x80"}) {
    CHECK_CODE(check_metadata({{"x", str(bad)}}), Code::kInvalidArgument);
    CHECK_CODE(check_metadata({{bad, num(1)}}), Code::kInvalidArgument);
    CHECK_CODE(check_metadata({{"x", object({{bad, num(1)}})}}), Code::kInvalidArgument);
    CHECK_CODE(check_filter(leaf(Op::kEq, "x", {str(bad)})), Code::kInvalidArgument);
    CHECK_CODE(check_filter(leaf(Op::kEq, bad, {num(1)})), Code::kInvalidArgument);
    CHECK_CODE(check_filter(leaf(Op::kExists, bad, {})), Code::kInvalidArgument);
  }
}

TEST_CASE("review: limits hold exactly and say which kind of error it is") {
  const auto nested_list = [](int levels) {
    Value v = num(1);
    for (int i = 0; i < levels; ++i) {
      List outer;
      outer.push_back(std::move(v));  // a brace list would copy, and a deep copy ends the stack of this test
      v = list(std::move(outer));
    }
    return v;
  };
  REQUIRE_OK(check_metadata({{"x", nested_list(15)}}));
  MESSAGE("metadata depth 17: ", check_metadata({{"x", nested_list(16)}}).to_string());
  CHECK_FALSE(check_metadata({{"x", nested_list(16)}}).ok());
  Object deep;
  deep["x"] = nested_list(300);
  CHECK_FALSE(check_metadata(deep).ok());

  const auto nested_not = [](int levels) {
    Filter f = leaf(Op::kExists, "x", {});
    for (int i = 1; i < levels; ++i) {
      std::vector<Filter> inner;
      inner.push_back(std::move(f));
      f = group(Op::kNot, std::move(inner));
    }
    return f;
  };
  REQUIRE_OK(check_filter(nested_not(16)));
  MESSAGE("filter depth 17: ", check_filter(nested_not(17)).to_string());
  CHECK_FALSE(check_filter(nested_not(17)).ok());
  CHECK_FALSE(check_filter(nested_not(300)).ok());

  const auto wide = [](size_t leaves) { return group(Op::kOr, std::vector<Filter>(leaves, leaf(Op::kExists, "x", {}))); };
  REQUIRE_OK(check_filter(wide(1023)));
  MESSAGE("filter with 1025 parts: ", check_filter(wide(1024)).to_string());
  CHECK_FALSE(check_filter(wide(1024)).ok());

  REQUIRE_OK(check_filter(leaf(Op::kIn, "x", std::vector<Value>(10'000, num(1)))));
  MESSAGE("filter with 10001 values: ", check_filter(leaf(Op::kIn, "x", std::vector<Value>(10'001, num(1)))).to_string());
  CHECK_FALSE(check_filter(leaf(Op::kIn, "x", std::vector<Value>(10'001, num(1)))).ok());
  CHECK_FALSE(check_filter(leaf(Op::kEq, "x", {list(List(10'001, num(1)))})).ok());
  Object huge;
  for (int i = 0; i < 10'001; ++i) huge["k" + std::to_string(i)] = num(i);
  CHECK_FALSE(check_filter(leaf(Op::kEq, "x", {object(huge)})).ok());
  CHECK_FALSE(check_filter(group(Op::kAnd, {leaf(Op::kIn, "x", std::vector<Value>(5'000, num(1))),
                                            leaf(Op::kIn, "x", std::vector<Value>(5'001, num(1)))})).ok());

  // The size limit is about the stored form.
  const size_t overhead = stored({{"x", str(std::string(1'000'000, 'a'))}}).size() - 1'000'000;
  const size_t fits = kMaxMetadataBytes - overhead;
  CHECK(stored({{"x", str(std::string(fits, 'a'))}}).size() == kMaxMetadataBytes);
  REQUIRE_OK(check_metadata({{"x", str(std::string(fits, 'a'))}}));
  MESSAGE("metadata one byte too large: ", check_metadata({{"x", str(std::string(fits + 1, 'a'))}}).to_string());
  CHECK_FALSE(check_metadata({{"x", str(std::string(fits + 1, 'a'))}}).ok());
}

TEST_CASE("review: a filter of a wrong shape is refused") {
  const Filter ok = leaf(Op::kExists, "x", {});
  CHECK_CODE(check_filter(group(Op::kAnd, {})), Code::kInvalidArgument);
  CHECK_CODE(check_filter(group(Op::kOr, {})), Code::kInvalidArgument);
  CHECK_CODE(check_filter(group(Op::kNot, {})), Code::kInvalidArgument);
  CHECK_CODE(check_filter(group(Op::kNot, {ok, ok})), Code::kInvalidArgument);
  CHECK_CODE(check_filter(leaf(Op::kIn, "x", {})), Code::kInvalidArgument);
  CHECK_CODE(check_filter(leaf(Op::kExists, "x", {num(1)})), Code::kInvalidArgument);
  CHECK_CODE(check_filter(Filter{}), Code::kInvalidArgument);
  for (const Op op : {Op::kEq, Op::kNe, Op::kLt, Op::kLte, Op::kGt, Op::kGte, Op::kContains}) {
    CHECK_CODE(check_filter(leaf(op, "x", {})), Code::kInvalidArgument);
    CHECK_CODE(check_filter(leaf(op, "x", {num(1), num(2)})), Code::kInvalidArgument);
    Filter f = leaf(op, "x", {num(1)});
    f.children.push_back(ok);
    CHECK_CODE(check_filter(f), Code::kInvalidArgument);
  }
  Filter g = group(Op::kAnd, {ok});
  g.values.push_back(num(1));
  CHECK_CODE(check_filter(g), Code::kInvalidArgument);
  g.values.clear();
  g.field = "x";
  CHECK_CODE(check_filter(g), Code::kInvalidArgument);
}

TEST_CASE("review: fields_of and accepts") {
  const Filter f = group(Op::kAnd, {leaf(Op::kEq, "b", {num(1)}), group(Op::kNot, {leaf(Op::kExists, "a", {})}),
                                    leaf(Op::kIn, "b", {num(1)}), leaf(Op::kNe, "", {num(1)})});
  CHECK(fields_of(f) == std::vector<std::string>{"", "a", "b"});
  const std::vector<Value> kinds = {null(), str(""), num(1), real(1.0), yes(true), list({}), object({})};
  const std::map<FieldType, std::vector<bool>> want = {{FieldType::kString, {true, true, false, false, false, false, false}},
                                                       {FieldType::kInt, {true, false, true, false, false, false, false}},
                                                       {FieldType::kFloat, {true, false, true, true, false, false, false}},
                                                       {FieldType::kBool, {true, false, false, false, true, false, false}}};
  for (const auto& [type, answers] : want) {
    for (size_t i = 0; i < kinds.size(); ++i) CHECK(accepts(type, kinds[i]) == answers[i]);
  }
}

TEST_CASE("review: find_rows refuses an index that does not fit") {
  const FieldIndex three = test::must(FieldIndex::build(FieldType::kInt, {num(1), std::nullopt, null()}));
  const auto none = [](uint32_t) { return ByteSpan(); };
  const Filter f = leaf(Op::kEq, "i", {num(1)});
  CHECK_CODE(find_rows(f, 2, {{"i", &three}}, none, kGoOn).status(), Code::kInvalidArgument);
  CHECK_CODE(find_rows(f, 4, {{"i", &three}}, none, kGoOn).status(), Code::kInvalidArgument);
  CHECK_CODE(find_rows(f, 3, {{"i", nullptr}}, none, kGoOn).status(), Code::kInvalidArgument);
  CHECK(test::must(find_rows(f, 3, {{"i", &three}}, none, kGoOn)).rows.count() == 1);
}

TEST_CASE("review: the UTF-8 rule of the filter equals the table of RFC 3629") {
  const auto in = [](int b, int low, int high) { return b >= low && b <= high; };
  const auto legal = [&](const std::string& t) {
    const auto b = [&](size_t i) { return static_cast<int>(static_cast<unsigned char>(t[i])); };
    const auto tail = [&](size_t i) { return in(b(i), 0x80, 0xBF); };
    if (t.size() == 1) return b(0) < 0x80;
    if (t.size() == 2) return (b(0) < 0x80 && b(1) < 0x80) || (in(b(0), 0xC2, 0xDF) && tail(1));
    if (t.size() == 3) {
      if (!tail(2)) return false;
      if (b(0) == 0xE0) return in(b(1), 0xA0, 0xBF);
      if (b(0) == 0xED) return in(b(1), 0x80, 0x9F);
      return in(b(0), 0xE1, 0xEF) && tail(1);
    }
    if (!tail(2) || !tail(3)) return false;
    if (b(0) == 0xF0) return in(b(1), 0x90, 0xBF);
    if (b(0) == 0xF4) return in(b(1), 0x80, 0x8F);
    return in(b(0), 0xF1, 0xF3) && tail(1);
  };
  size_t wrong = 0, tried = 0;
  const auto check = [&](const std::vector<int>& bytes) {
    std::string t;
    for (const int b : bytes) t.push_back(static_cast<char>(static_cast<unsigned char>(b)));
    ++tried;
    if (check_metadata({{"x", str(t)}}).ok() != legal(t)) ++wrong;
  };
  for (int a = 0; a < 256; ++a) {
    check({a});
    for (int b = 0; b < 256; ++b) {
      check({a, b});
      if (a < 0xE0) continue;
      for (const int c : {0x7F, 0x80, 0xBF, 0xC0}) {
        if (a < 0xF0) check({a, b, c});
        else for (const int d : {0x7F, 0x80, 0xBF, 0xC0}) check({a, b, c, d});
      }
    }
  }
  MESSAGE("tried ", tried);
  CHECK(wrong == 0);
}

TEST_CASE("review: a hostile file cannot nest too deep, and a claimed row count costs memory") {
  // 200,000 lists inside each other in 1 MiB.
  constexpr uint32_t kLevels = 200'000;
  ByteWriter out;
  out.put_string("a");
  for (uint32_t i = 1; i <= kLevels; ++i) {
    out.put(uint8_t{6});
    out.put(uint32_t{(kLevels - i) * 5});
  }
  REQUIRE(out.size() < kMaxMetadataBytes);
  CHECK_CODE(read_object(out.span()).status(), Code::kDamaged);

  // An index without any value: 61 bytes, and the row count is what the file claims.
  constexpr uint32_t kClaimed = 400'000'000;
  ByteWriter index;
  index.put(uint8_t{2});
  index.put(kClaimed);
  for (int i = 0; i < 7; ++i) index.put(uint64_t{0});
  const auto back = FieldIndex::read(index.span(), FieldType::kInt, kClaimed);
  MESSAGE("index of ", index.size(), " bytes accepted: ", back.ok(), ", memory: ", back.ok() ? back->memory_bytes() : 0);
}

TEST_CASE("review: a value in a filter has the depth limit of a value in a row") {
  const auto nested = [](int lists) {
    Value v = num(1);
    for (int i = 0; i < lists; ++i) {
      List outer;
      outer.push_back(std::move(v));
      v = list(std::move(outer));
    }
    return v;
  };
  for (const Op op : {Op::kEq, Op::kNe, Op::kIn, Op::kContains}) {
    CHECK_CODE(check_filter(leaf(op, "x", {nested(15)})), Code::kOk);
    CHECK_CODE(check_filter(leaf(op, "x", {nested(16)})), Code::kTooLarge);
  }
}

TEST_CASE("review: or does not read a row again that already passed") {
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kInt, {num(1), num(1), num(2)}));
  uint32_t reads = 0;
  const auto read = [&](uint32_t) { ++reads; return ByteSpan(); };
  const Filter f = group(Op::kOr, {leaf(Op::kEq, "other", {num(1)}), leaf(Op::kEq, "i", {num(1)})});
  CHECK(test::must(find_rows(f, 3, {{"i", &index}}, read, kGoOn)).rows.count() == 2);
  CHECK(reads == 1);
}

TEST_CASE("review: memory_bytes counts every table of an index") {
  constexpr uint32_t kCount = 50'000;
  std::vector<std::optional<Value>> ints, floats;
  for (uint32_t i = 0; i < kCount; ++i) ints.push_back(num(i));
  for (uint32_t i = 0; i < kCount; ++i) floats.push_back(real(i + 0.5));
  constexpr uint64_t kLeast = uint64_t{kCount} * (8 + 4 + 4);  // key, start and row
  CHECK(test::must(FieldIndex::build(FieldType::kInt, ints)).memory_bytes() >= kLeast);
  CHECK(test::must(FieldIndex::build(FieldType::kFloat, floats)).memory_bytes() >= kLeast);
}
