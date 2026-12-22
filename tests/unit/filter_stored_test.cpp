// Stored bytes of metadata and of the field index: one form for each object, and no trust in bytes
// that somebody else may have written.
#include <algorithm>
#include <limits>
#include <random>

#include "filter/filter.h"
#include "test_util.h"

using namespace vw;
using namespace vw::filter;

namespace {

FieldIndex index_of(FieldType type, const std::vector<std::optional<Value>>& values) {
  return test::must(FieldIndex::build(type, values));
}

Bytes stored(const Object& object) {
  ByteWriter out;
  write_object(out, object);
  return out.take();
}

Bytes stored(const FieldIndex& index) {
  ByteWriter out;
  index.write(out);
  return out.take();
}

const Object kSample = {{"empty", {List{}}},
                        {"list", {List{{1}, {"two"}, {List{{nullptr}, {true}}}, {Object{{"k", {-0.0}}}}}}},
                        {"n", {std::numeric_limits<int64_t>::min()}},
                        {"object", {Object{{"a", {false}}, {"b", {Object{}}}}}},
                        {"x", {1.5}},
                        {"\u0928\u093E\u092E", {"\u0906\u0930"}}};

std::vector<std::optional<Value>> sample_values(FieldType type) {
  switch (type) {
    case FieldType::kString: return {{{"b"}}, std::nullopt, {{""}}, {{nullptr}}, {{"b"}}, {{"a"}}};
    case FieldType::kInt: return {{{7}}, std::nullopt, {{-7}}, {{nullptr}}, {{7}}, {{INT64_MAX}}};
    case FieldType::kFloat: return {{{-0.0}}, std::nullopt, {{INT64_MAX}}, {{nullptr}}, {{0}}, {{1.5}}};
    case FieldType::kBool: return {{{true}}, std::nullopt, {{false}}, {{nullptr}}, {{true}}, {{true}}};
  }
  return {};
}
constexpr FieldType kTypes[] = {FieldType::kString, FieldType::kInt, FieldType::kFloat, FieldType::kBool};

// Every single byte set to several values, every cut, and `rounds` random mixes of changes.
template <class Check>
void with_damage(const Bytes& good, uint64_t seed, int rounds, const Check& check) {
  // Exact allocations, so that the memory checker sees a read of one byte too many.
  for (size_t size = 0; size < good.size(); ++size) check(Bytes(good.begin(), good.begin() + static_cast<long>(size)));
  for (size_t at = 0; at < good.size(); ++at) {
    for (int value : {0, 1, 2, 5, 6, 7, 8, 0x7F, 0x80, 0xFF, good[at] + 1, good[at] - 1, good[at] ^ 0x80}) {
      Bytes changed = good;
      changed[at] = static_cast<uint8_t>(value);
      check(changed);
    }
  }
  std::mt19937_64 random(seed);
  for (int round = 0; round < rounds; ++round) {
    Bytes changed = good;
    for (uint64_t changes = 1 + random() % 4; changes > 0; --changes) {
      const size_t at = random() % changed.size();
      switch (random() % 3) {
        case 0: changed[at] = static_cast<uint8_t>(random()); break;
        case 1: changed.erase(changed.begin() + static_cast<long>(at)); break;
        default: changed.insert(changed.begin() + static_cast<long>(at), static_cast<uint8_t>(random() % 9)); break;
      }
      if (changed.empty()) changed.push_back(0);
    }
    check(changed);
  }
}

}  // namespace

TEST_CASE("an object survives a round trip with its exact types") {
  REQUIRE_OK(check_metadata(kSample));
  const Object back = test::must(read_object(stored(kSample)));
  CHECK(stored(back) == stored(kSample));
  CHECK(equal({back}, {kSample}));
  CHECK(std::holds_alternative<double>(back.at("x").data));
  CHECK(std::holds_alternative<int64_t>(back.at("n").data));
  CHECK(stored(Object{}).empty());
  CHECK(test::must(read_object({})).empty());
}

TEST_CASE("read_object refuses every form that write_object does not make") {
  const auto entry = [](std::string_view key, std::initializer_list<int> value) {
    ByteWriter out;
    out.put_string(key);
    for (int byte : value) out.put(static_cast<uint8_t>(byte));
    return out.take();
  };
  const auto joined = [](Bytes a, const Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
  };
  CHECK(read_object(entry("a", {0})).ok());
  CHECK(read_object(joined(entry("a", {0}), entry("b", {0}))).ok());
  const std::vector<Bytes> bad = {
      joined(entry("b", {0}), entry("a", {0})),               // keys out of order
      joined(entry("a", {0}), entry("a", {0})),               // the same key twice
      entry("\xFF", {0}),                                     // key is not UTF-8
      entry("a", {8}),                                        // unknown tag
      entry("a", {5, 2, 0, 0, 0, 0xC0, 0x80}),                // overlong UTF-8
      entry("a", {5, 3, 0, 0, 0, 0xED, 0xA0, 0x80}),          // a surrogate
      entry("a", {5, 4, 0, 0, 0, 0xF4, 0x90, 0x80, 0x80}),    // above U+10FFFF
      entry("a", {4, 0, 0, 0, 0, 0, 0, 0xF0, 0x7F}),          // infinity
      entry("a", {4, 0, 0, 0, 0, 0, 0, 0xF8, 0x7F}),          // not a number
      entry("a", {5, 0xFF, 0xFF, 0xFF, 0xFF}),                // a length past the end
      entry("a", {6, 2, 0, 0, 0, 3, 0}),                      // an item that is cut
      entry("a", {0, 0}),                                     // a byte too many
  };
  for (const Bytes& bytes : bad) CHECK_CODE(read_object(bytes).status(), Code::kDamaged);
}

TEST_CASE("damaged metadata never breaks a reader, and accepted bytes are the one stored form") {
  const uint64_t seed = test::seed_or(7);
  CAPTURE(seed);
  uint64_t accepted = 0;
  with_damage(stored(kSample), seed, 20'000, [&](const Bytes& bytes) {
    // Also for bytes that read_object refuses: a wrong answer is allowed there, a crash is not.
    for (const auto& [field, value] : kSample) {
      for (Op op : {Op::kEq, Op::kLt, Op::kContains, Op::kExists}) {
        const Filter rule = {op, field, {value}, {}};
        static_cast<void>(matches_stored(rule, bytes));
      }
    }
    const Result<Object> object = read_object(bytes);
    if (!object.ok()) return;
    ++accepted;
    REQUIRE(stored(object.value()) == bytes);
    REQUIRE_OK(check_metadata(object.value()));
  });
  CHECK(accepted > 100);
}

TEST_CASE("the metadata limits are exact: 16 levels and 1 MiB") {
  Value deep = {List{}};
  for (int level = 3; level <= 16; ++level) deep = {List{deep}};
  const Object allowed = {{"a", deep}};
  CHECK(check_metadata(allowed).ok());
  CHECK(read_object(stored(allowed)).ok());
  const Object too_deep = {{"a", {List{deep}}}};
  CHECK_CODE(check_metadata(too_deep), Code::kTooLarge);
  CHECK_CODE(read_object(stored(too_deep)).status(), Code::kDamaged);
  CHECK_CODE(check_metadata({{"a", {Object{{"b", deep}}}}}), Code::kTooLarge);

  const size_t overhead = stored({{"a", {""}}}).size();
  const Object largest = {{"a", {std::string((1U << 20) - overhead, 'x')}}};
  CHECK(check_metadata(largest).ok());
  CHECK(read_object(stored(largest)).ok());
  const Object too_large = {{"a", {std::string((1U << 20) - overhead + 1, 'x')}}};
  CHECK_CODE(check_metadata(too_large), Code::kTooLarge);
  CHECK_CODE(read_object(stored(too_large)).status(), Code::kDamaged);
}

TEST_CASE("metadata with a bad number or bad UTF-8 is refused at every depth") {
  for (const Object& bad : {Object{{"a", {INFINITY}}}, Object{{"a", {List{{NAN}}}}}, Object{{"\xFF", {1}}},
                            Object{{"a", {"\xED\xA0\x80"}}}, Object{{"a", {Object{{"\x80", {1}}}}}},
                            Object{{"a", {List{{"ab\xC3"}}}}}}) {
    CHECK_CODE(check_metadata(bad), Code::kInvalidArgument);
  }
}

TEST_CASE("a field index survives a round trip") {
  for (FieldType type : kTypes) {
    CAPTURE(field_type_name(type));
    const FieldIndex index = index_of(type, sample_values(type));
    const Bytes bytes = stored(index);
    const FieldIndex back = test::must(FieldIndex::read(bytes, type, 6));
    CHECK(stored(back) == bytes);
    CHECK(back.type() == type);
    CHECK(back.memory_bytes() > 0);
    CHECK(back.find({Op::kExists, "", {}, {}}).count() == 4);
    CHECK(back.find({Op::kEq, "", {{nullptr}}, {}}).count() == 1);
  }
}

TEST_CASE("a field index counts the memory of long keys") {
  const FieldIndex index = index_of(FieldType::kString, {{{std::string(100'000, 'x')}}});
  CHECK(index.memory_bytes() > 100'000);
}

TEST_CASE("a field index with another type or row count is refused") {
  const Bytes bytes = stored(index_of(FieldType::kInt, sample_values(FieldType::kInt)));
  CHECK_CODE(FieldIndex::read(bytes, FieldType::kBool, 6).status(), Code::kDamaged);
  CHECK_CODE(FieldIndex::read(bytes, FieldType::kInt, 5).status(), Code::kDamaged);
  CHECK_CODE(FieldIndex::read(bytes, FieldType::kInt, 7).status(), Code::kDamaged);
}

TEST_CASE("a field index refuses wrong rows, keys and counts") {
  // The layout of an int index: type, rows, nulls, strings (no keys, no rows), ints, floats.
  struct Parts {
    std::vector<uint32_t> nulls = {2};
    std::vector<int64_t> keys = {5, 9};
    std::vector<uint32_t> ends = {2, 3};
    std::vector<uint32_t> rows = {0, 3, 1};
    uint64_t float_keys = 0;
  };
  const auto accepts_parts = [](const Parts& parts) {
    ByteWriter out;
    out.put(uint8_t{2});
    out.put(uint32_t{4});
    out.put(uint64_t{parts.nulls.size()});
    for (uint32_t row : parts.nulls) out.put(row);
    out.put(uint64_t{0});
    out.put(uint64_t{0});
    out.put(uint64_t{parts.keys.size()});
    for (int64_t key : parts.keys) out.put(key);
    for (uint32_t end : parts.ends) out.put(end);
    out.put(uint64_t{parts.rows.size()});
    for (uint32_t row : parts.rows) out.put(row);
    out.put(parts.float_keys);
    out.put(uint64_t{0});
    const Result<FieldIndex> index = FieldIndex::read(out.span(), FieldType::kInt, 4);
    if (!index.ok()) CHECK(index.status().code() == Code::kDamaged);
    return index.ok();
  };
  CHECK(accepts_parts({}));
  CHECK_FALSE(accepts_parts({.rows = {0, 4, 1}}));           // row 4 of 4 rows
  CHECK_FALSE(accepts_parts({.rows = {0, UINT32_MAX, 1}}));
  CHECK_FALSE(accepts_parts({.nulls = {4}}));
  CHECK_FALSE(accepts_parts({.nulls = {2, 2}}));
  CHECK_FALSE(accepts_parts({.rows = {0, 2, 1}}));           // row 2 is null as well
  CHECK_FALSE(accepts_parts({.rows = {0, 3, 3}}));           // row 3 has two values
  CHECK_FALSE(accepts_parts({.rows = {3, 0, 1}}));           // rows out of order
  CHECK_FALSE(accepts_parts({.keys = {9, 5}}));
  CHECK_FALSE(accepts_parts({.keys = {5, 5}}));
  CHECK_FALSE(accepts_parts({.ends = {0, 3}}));              // a key without rows
  CHECK_FALSE(accepts_parts({.ends = {3, 2}}));
  CHECK_FALSE(accepts_parts({.ends = {2, 4}}));              // an end past the rows
  CHECK_FALSE(accepts_parts({.ends = {2, 2}}));
  CHECK_FALSE(accepts_parts({.float_keys = 1}));
  CHECK_FALSE(accepts_parts({.float_keys = UINT64_MAX}));    // must not reserve this much memory
}

// Reads the bytes of an index apart from the code under test and gives the value of each row.
std::vector<std::optional<Value>> values_in(const Bytes& bytes) {
  ByteReader in(bytes);
  const auto type = static_cast<FieldType>(in.get<uint8_t>());
  std::vector<std::optional<Value>> values(in.get<uint32_t>());
  for (uint64_t left = in.get<uint64_t>(); left > 0; --left) values.at(in.get<uint32_t>()) = Value{nullptr};
  const auto read_table = [&](const auto& read_key) {
    std::vector<Value> keys;
    for (uint64_t left = in.get<uint64_t>(); left > 0; --left) keys.push_back(read_key());
    std::vector<uint32_t> ends;
    for (size_t i = 0; i < keys.size(); ++i) ends.push_back(in.get<uint32_t>());
    const uint64_t rows = in.get<uint64_t>();
    for (uint64_t at = 0, key = 0; at < rows; ++at) {
      while (at >= ends.at(key)) ++key;
      values.at(in.get<uint32_t>()) = keys.at(key);
    }
  };
  read_table([&] { return Value{std::string(in.get_string(1000))}; });
  read_table([&] {
    const int64_t number = in.get<int64_t>();
    return type == FieldType::kBool ? Value{number == 1} : Value{number};
  });
  read_table([&] { return Value{in.get<double>()}; });
  REQUIRE(in.ok());
  REQUIRE(in.at_end());
  return values;
}

TEST_CASE("a damaged field index never breaks a reader, and accepted bytes are the one stored form") {
  const uint64_t seed = test::seed_or(11);
  CAPTURE(seed);
  for (FieldType type : kTypes) {
    uint64_t accepted = 0;
    with_damage(stored(index_of(type, sample_values(type))), seed, 20'000, [&](const Bytes& bytes) {
      const Result<FieldIndex> index = FieldIndex::read(bytes, type, 6);
      if (!index.ok()) return;
      ++accepted;
      REQUIRE(stored(index.value()) == bytes);
      REQUIRE(stored(index_of(type, values_in(bytes))) == bytes);  // build gives the same bytes
      for (Op op : {Op::kEq, Op::kNe, Op::kLt, Op::kGte, Op::kExists}) {
        for (const auto& value : sample_values(type)) {
          if (value) static_cast<void>(index->find({op, "", {*value}, {}}));
        }
      }
    });
    CHECK_MESSAGE(accepted > 0, field_type_name(type));
  }
}

TEST_CASE("a float index refuses a number that build stores in another way") {
  // One row, and one key in the table of integers or in the table of floats.
  const auto accepts_key = [](std::optional<int64_t> integer, std::optional<double> number) {
    ByteWriter out;
    out.put(uint8_t{3});
    out.put(uint32_t{1});
    for (int zeros = 0; zeros < 3; ++zeros) out.put(uint64_t{0});  // nulls, string keys, their rows
    const auto put_table = [&](const auto& key) {
      out.put(uint64_t{key ? 1U : 0U});
      if (key) out.put(*key);
      if (key) out.put(uint32_t{1});
      out.put(uint64_t{key ? 1U : 0U});
      if (key) out.put(uint32_t{0});
    };
    put_table(integer);
    put_table(number);
    return FieldIndex::read(out.span(), FieldType::kFloat, 1).ok();
  };
  CHECK(accepts_key(std::nullopt, 0.0));
  CHECK_FALSE(accepts_key(std::nullopt, -0.0));  // equal to 0.0
  CHECK_FALSE(accepts_key(std::nullopt, std::numeric_limits<double>::infinity()));
  CHECK_FALSE(accepts_key(std::nullopt, std::numeric_limits<double>::quiet_NaN()));
  CHECK(accepts_key((1LL << 53) + 1, std::nullopt));  // no float is equal to it
  CHECK_FALSE(accepts_key(1LL << 53, std::nullopt));
  CHECK_FALSE(accepts_key(0, std::nullopt));
  CHECK_FALSE(accepts_key(INT64_MIN, std::nullopt));
}

TEST_CASE("a field index is not built from values of another type") {
  // A merge reads the values from files, so this is damage and no reason to stop the process.
  const auto build = [](FieldType type, const Value& value) { return FieldIndex::build(type, {std::nullopt, value}).status(); };
  CHECK(build(FieldType::kFloat, {1}).ok());
  CHECK(build(FieldType::kInt, {nullptr}).ok());
  CHECK_CODE(build(FieldType::kInt, {1.0}), Code::kDamaged);
  CHECK_CODE(build(FieldType::kInt, {true}), Code::kDamaged);
  CHECK_CODE(build(FieldType::kInt, {"1"}), Code::kDamaged);
  CHECK_CODE(build(FieldType::kBool, {1}), Code::kDamaged);
  CHECK_CODE(build(FieldType::kFloat, {false}), Code::kDamaged);
  CHECK_CODE(build(FieldType::kString, {List{{"x"}}}), Code::kDamaged);
  CHECK_CODE(build(FieldType::kString, {Object{}}), Code::kDamaged);
}

TEST_CASE("an error message holds the start of a long field name only") {
  const std::string name = std::string(63, 'k') + "\u5317" + std::string(100'000, 'x');  // byte 64 is inside a character
  const std::string shown = "'" + std::string(63, 'k') + "...'";
  const Status in_row = check_metadata({{name, {std::numeric_limits<double>::infinity()}}});
  CHECK_CODE(in_row, Code::kInvalidArgument);
  CHECK(in_row.message().find(shown) != std::string::npos);
  CHECK(in_row.message().size() < 300);
  const Status in_search = find_rows({Op::kExists, "a", {}, {}}, 1, {{name, nullptr}}, [](uint32_t) { return ByteSpan(); },
                                     [] { return false; }).status();
  CHECK(in_search.message().find(shown) != std::string::npos);
  CHECK(in_search.message().size() < 300);
  const Status short_name = check_metadata({{std::string(64, 'k'), {std::numeric_limits<double>::infinity()}}});
  CHECK(short_name.message().find("'" + std::string(64, 'k') + "'") != std::string::npos);
}
