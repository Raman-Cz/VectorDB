// Every way to run a filter against a second set of rules. An independent reviewer wrote these rules
// from docs/API.md section 6 and filter.h, before he read any .cpp file. Keep them independent.
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <limits>
#include <random>
#include <thread>

#include "filter/filter.h"
#include "test_util.h"

namespace {

using namespace vw;
using namespace vw::filter;

constexpr int64_t kBig = int64_t{1} << 53;
constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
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

// ---- the reference -----------------------------------------------------------------------------

int order_int_real(int64_t i, double d) {
  if (d >= 9223372036854775808.0) return -1;
  if (d < -9223372036854775808.0) return 1;
  const double whole = std::floor(d);
  const auto w = static_cast<int64_t>(whole);
  if (i != w) return i < w ? -1 : 1;
  return d > whole ? -1 : 0;
}
template <class T>
int sign(const T& a, const T& b) {
  return a < b ? -1 : (b < a ? 1 : 0);
}
std::optional<int> ref_order(const Value& a, const Value& b) {
  const auto* ai = std::get_if<int64_t>(&a.data);
  const auto* bi = std::get_if<int64_t>(&b.data);
  const auto* ad = std::get_if<double>(&a.data);
  const auto* bd = std::get_if<double>(&b.data);
  const auto* as = std::get_if<std::string>(&a.data);
  const auto* bs = std::get_if<std::string>(&b.data);
  if (ai != nullptr && bi != nullptr) return sign(*ai, *bi);
  if (ad != nullptr && bd != nullptr) return sign(*ad, *bd);
  if (ai != nullptr && bd != nullptr) return order_int_real(*ai, *bd);
  if (ad != nullptr && bi != nullptr) return -order_int_real(*bi, *ad);
  if (as != nullptr && bs != nullptr) {
    for (size_t i = 0; i < std::min(as->size(), bs->size()); ++i) {
      const auto x = static_cast<unsigned char>((*as)[i]);
      const auto y = static_cast<unsigned char>((*bs)[i]);
      if (x != y) return x < y ? -1 : 1;
    }
    return sign(as->size(), bs->size());
  }
  return std::nullopt;
}
bool ref_equal(const Value& a, const Value& b) {
  if (const auto o = ref_order(a, b)) return *o == 0;
  if (a.data.index() != b.data.index()) return false;
  if (const auto* x = std::get_if<bool>(&a.data)) return *x == std::get<bool>(b.data);
  if (std::holds_alternative<std::nullptr_t>(a.data)) return true;
  if (const auto* x = std::get_if<List>(&a.data)) {
    const auto& y = std::get<List>(b.data);
    if (x->size() != y.size()) return false;
    for (size_t i = 0; i < y.size(); ++i) {
      if (!ref_equal((*x)[i], y[i])) return false;
    }
    return true;
  }
  if (const auto* x = std::get_if<Object>(&a.data)) {
    const auto& y = std::get<Object>(b.data);
    if (x->size() != y.size()) return false;
    for (const auto& [key, value] : *x) {
      const auto at = y.find(key);
      if (at == y.end() || !ref_equal(value, at->second)) return false;
    }
    return true;
  }
  return false;
}
bool ref_holds(const Filter& f, const Object& row) {
  if (f.op == Op::kAnd) {
    for (const auto& c : f.children) if (!ref_holds(c, row)) return false;
    return true;
  }
  if (f.op == Op::kOr) {
    for (const auto& c : f.children) if (ref_holds(c, row)) return true;
    return false;
  }
  if (f.op == Op::kNot) return !ref_holds(f.children[0], row);
  const auto at = row.find(f.field);
  const bool here = at != row.end();
  if (f.op == Op::kNe) return !here || !ref_equal(at->second, f.values[0]);
  if (!here) return false;
  const Value& v = at->second;
  if (f.op == Op::kExists) return !std::holds_alternative<std::nullptr_t>(v.data);
  if (f.op == Op::kEq) return ref_equal(v, f.values[0]);
  if (f.op == Op::kIn) {
    for (const auto& w : f.values) if (ref_equal(v, w)) return true;
    return false;
  }
  if (f.op == Op::kContains) {
    const auto* items = std::get_if<List>(&v.data);
    if (items == nullptr) return false;
    for (const auto& item : *items) if (ref_equal(item, f.values[0])) return true;
    return false;
  }
  const auto o = ref_order(v, f.values[0]);
  if (!o) return false;
  if (f.op == Op::kLt) return *o < 0;
  if (f.op == Op::kLte) return *o <= 0;
  if (f.op == Op::kGt) return *o > 0;
  return *o >= 0;
}

// ---- random input ------------------------------------------------------------------------------

using Rng = std::mt19937_64;
size_t pick(Rng& r, size_t n) { return static_cast<size_t>(r() % n); }

const std::vector<int64_t> kInts = {0, 1, -1, 2, 7, kBig - 1, kBig, kBig + 1, kBig + 2, kBig + 3, -kBig, -kBig - 1,
                                    -kBig - 2, kMax, kMax - 1, kMax - 511, kMax - 512, kMax - 1023, kMax - 1024,
                                    kMin, kMin + 1, kMin + 1024, kMin + 1025};
const std::vector<double> kReals = {0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 1.5, 2.0, 7.0, 6.999999999999999, 9007199254740991.0,
                                    9007199254740992.0, 9007199254740994.0, -9007199254740992.0, -9007199254740994.0,
                                    9223372036854775808.0, 9223372036854774784.0, 9223372036854773760.0,
                                    -9223372036854775808.0, -9223372036854774784.0, -9223372036854777856.0,
                                    9223372036854777856.0, DBL_MAX, -DBL_MAX, DBL_MIN, 4.9406564584124654e-324,
                                    -4.9406564584124654e-324, 1e300, -1e300, 1e19, -1e19};
const std::vector<std::string> kStrings = {"", std::string(1, '\0'), std::string("a\0", 2), "a", "ab", "b", "A", "é",
                                           "e\xCC\x81", "1", "true", "null", "\xF0\x9F\x98\x80", "\x7F", std::string(300, 'a'),
                                           std::string(300, 'a') + "b"};

Value scalar(Rng& r) {
  switch (pick(r, 5)) {
    case 0: return num(kInts[pick(r, kInts.size())]);
    case 1: return real(kReals[pick(r, kReals.size())]);
    case 2: return str(kStrings[pick(r, kStrings.size())]);
    case 3: return yes(pick(r, 2) == 0);
    default: return null();
  }
}
Value any(Rng& r, int depth) {
  const size_t kind = pick(r, 10);
  if (depth == 0 || kind < 6) return scalar(r);
  if (kind < 9) {
    List items;
    for (size_t n = pick(r, 4); n > 0; --n) items.push_back(any(r, depth - 1));
    return list(std::move(items));
  }
  Object items;
  for (size_t n = pick(r, 3); n > 0; --n) items[kStrings[pick(r, 5)]] = any(r, depth - 1);
  return object(std::move(items));
}
Value typed(Rng& r, FieldType type) {
  if (pick(r, 6) == 0) return null();
  switch (type) {
    case FieldType::kString: return str(kStrings[pick(r, kStrings.size())]);
    case FieldType::kInt: return num(kInts[pick(r, kInts.size())]);
    case FieldType::kBool: return yes(pick(r, 2) == 0);
    default: return pick(r, 2) == 0 ? num(kInts[pick(r, kInts.size())]) : real(kReals[pick(r, kReals.size())]);
  }
}

const std::vector<std::pair<std::string, FieldType>> kDeclared = {
    {"s", FieldType::kString}, {"i", FieldType::kInt}, {"f", FieldType::kFloat}, {"b", FieldType::kBool}};
const std::vector<std::string> kNames = {"s", "i", "f", "b", "x", "y", "", "zz"};

Object random_row(Rng& r) {
  Object row;
  for (const auto& [name, type] : kDeclared) if (pick(r, 4) != 0) row[name] = typed(r, type);
  if (pick(r, 4) != 0) row["x"] = any(r, 3);
  if (pick(r, 2) != 0) row["y"] = any(r, 1);
  if (pick(r, 3) == 0) row[""] = scalar(r);
  return row;
}
Filter random_filter(Rng& r, int depth) {
  if (depth > 0 && pick(r, 3) == 0) {
    const size_t kind = pick(r, 3);
    std::vector<Filter> children;
    for (size_t n = kind == 2 ? 1 : 1 + pick(r, 3); n > 0; --n) children.push_back(random_filter(r, depth - 1));
    return group(kind == 0 ? Op::kAnd : (kind == 1 ? Op::kOr : Op::kNot), std::move(children));
  }
  static const std::vector<Op> ops = {Op::kEq, Op::kNe, Op::kIn, Op::kLt, Op::kLte, Op::kGt, Op::kGte, Op::kExists, Op::kContains};
  const Op op = ops[pick(r, ops.size())];
  std::vector<Value> values;
  if (op == Op::kIn) for (size_t n = 1 + pick(r, 4); n > 0; --n) values.push_back(any(r, 1));
  else if (op != Op::kExists) values.push_back(pick(r, 3) == 0 ? any(r, 2) : scalar(r));
  return leaf(op, kNames[pick(r, kNames.size())], std::move(values));
}

Bytes stored(const Object& row) {
  ByteWriter out;
  write_object(out, row);
  return out.take();
}
FieldIndex again(const FieldIndex& index) {
  ByteWriter out;
  index.write(out);
  const Bytes bytes = out.take();
  return test::must(FieldIndex::read(bytes, index.type(), index.row_count()));
}

}  // namespace

TEST_CASE("review: equal and compare agree with exact arithmetic on every pair") {
  std::vector<Value> pool = {null(), yes(true), yes(false), list({}), object({}), list({num(1)}), list({real(1.0)}),
                             list({num(1), num(2)}), object({{"a", num(1)}}), object({{"a", real(1.0)}}), object({{"b", num(1)}}),
                             list({list({num(1)})}), list({null()}), list({yes(true)}), object({{"a", null()}})};
  for (const auto i : kInts) pool.push_back(num(i));
  for (const auto d : kReals) pool.push_back(real(d));
  for (const auto& s : kStrings) pool.push_back(str(s));
  size_t wrong = 0;
  for (const auto& a : pool) {
    for (const auto& b : pool) {
      if (equal(a, b) != ref_equal(a, b)) ++wrong;
      if (compare(a, b) != ref_order(a, b)) ++wrong;
    }
  }
  CHECK(wrong == 0);
  CHECK_FALSE(equal(num(kBig + 1), real(9007199254740992.0)));
  CHECK_FALSE(equal(num(kMax), real(9223372036854775808.0)));
  CHECK(equal(num(kMin), real(-9223372036854775808.0)));
  CHECK(equal(real(-0.0), num(0)));
}

TEST_CASE("review: every path gives the answer of the reference") {
  Rng r(test::seed_or(20261223));
  size_t differ_plain = 0, differ_stored = 0, differ_rows = 0, trues = 0, total = 0;
  for (int round = 0; round < 150; ++round) {
    const auto n = static_cast<uint32_t>(pick(r, 140));
    std::vector<Object> rows;
    std::vector<Bytes> bytes;
    for (uint32_t i = 0; i < n; ++i) {
      rows.push_back(random_row(r));
      REQUIRE_OK(check_metadata(rows.back()));
      bytes.push_back(stored(rows.back()));
      const Object back = test::must(read_object(bytes.back()));
      REQUIRE(stored(back) == bytes.back());
    }
    std::vector<FieldIndex> made;
    for (const auto& [name, type] : kDeclared) {
      std::vector<std::optional<Value>> column;
      for (const auto& row : rows) {
        const auto at = row.find(name);
        column.push_back(at == row.end() ? std::nullopt : std::optional<Value>(at->second));
      }
      made.push_back(test::must(FieldIndex::build(type, column)));
      if (round % 2 == 0) made.back() = again(made.back());
    }
    std::map<std::string, const FieldIndex*> indexes;
    for (size_t i = 0; i < kDeclared.size(); ++i) if (pick(r, 4) != 0) indexes[kDeclared[i].first] = &made[i];
    for (int q = 0; q < 60; ++q) {
      const Filter f = random_filter(r, 4);
      REQUIRE_OK(check_filter(f));
      const Bitmap found = test::must(find_rows(f, n, indexes, [&](uint32_t row) { return ByteSpan(bytes[row]); }, kGoOn)).rows;
      REQUIRE(found.size() == n);
      for (uint32_t i = 0; i < n; ++i) {
        const bool want = ref_holds(f, rows[i]);
        ++total;
        if (want) ++trues;
        if (matches(f, rows[i]) != want) ++differ_plain;
        if (matches_stored(f, bytes[i]) != want) ++differ_stored;
        if (found.test(i) != want) ++differ_rows;
      }
    }
  }
  MESSAGE("compared ", total, " answers, true: ", trues);
  CHECK(trues > total / 10);
  CHECK(trues < total * 9 / 10);
  CHECK(differ_plain == 0);
  CHECK(differ_stored == 0);
  CHECK(differ_rows == 0);
}

TEST_CASE("review: a field index answers every operation with every kind of value") {
  std::vector<Value> wanted = {null(), yes(true), yes(false), list({}), list({num(1)}), object({}), object({{"a", num(1)}})};
  for (const auto i : kInts) wanted.push_back(num(i));
  for (const auto d : kReals) wanted.push_back(real(d));
  for (const auto& s : kStrings) wanted.push_back(str(s));
  Rng r(test::seed_or(7));
  size_t wrong = 0;
  for (const auto& [name, type] : kDeclared) {
    for (const uint32_t n : {0U, 1U, 63U, 64U, 65U, 400U}) {
      std::vector<std::optional<Value>> column;
      for (uint32_t i = 0; i < n; ++i) column.push_back(pick(r, 5) == 0 ? std::nullopt : std::optional<Value>(typed(r, type)));
      const FieldIndex index = again(test::must(FieldIndex::build(type, column)));
      for (const Op op : {Op::kEq, Op::kNe, Op::kIn, Op::kLt, Op::kLte, Op::kGt, Op::kGte, Op::kExists, Op::kContains}) {
        for (const auto& w : wanted) {
          Filter f = leaf(op, name, op == Op::kExists ? std::vector<Value>{} : std::vector<Value>{w});
          if (op == Op::kIn) f.values.push_back(wanted[pick(r, wanted.size())]);
          const Bitmap found = index.find(f);
          for (uint32_t i = 0; i < n; ++i) {
            Object row;
            if (column[i]) row[name] = *column[i];
            if (found.test(i) != ref_holds(f, row)) ++wrong;
          }
        }
      }
    }
  }
  CHECK(wrong == 0);
}

TEST_CASE("review: changed object bytes are refused or are the one form of a legal object") {
  Rng r(test::seed_or(99));
  size_t accepted = 0;
  for (int round = 0; round < 60'000; ++round) {
    Bytes bytes = stored(random_row(r));
    if (bytes.empty()) continue;
    for (size_t n = 1 + pick(r, 3); n > 0; --n) {
      switch (pick(r, 4)) {
        case 0: bytes[pick(r, bytes.size())] = static_cast<uint8_t>(r()); break;
        case 1: bytes[pick(r, bytes.size())] ^= static_cast<uint8_t>(1U << pick(r, 8)); break;
        case 2: bytes.insert(bytes.begin() + static_cast<ptrdiff_t>(pick(r, bytes.size())), static_cast<uint8_t>(r())); break;
        default: if (bytes.size() > 1) bytes.erase(bytes.begin() + static_cast<ptrdiff_t>(pick(r, bytes.size()))); break;
      }
    }
    auto back = read_object(bytes);
    if (!back.ok()) continue;
    ++accepted;
    REQUIRE_OK(check_metadata(back.value()));
    REQUIRE(stored(back.value()) == bytes);
    const Filter f = random_filter(r, 2);
    REQUIRE(matches_stored(f, bytes) == ref_holds(f, back.value()));
  }
  MESSAGE("accepted ", accepted);
  CHECK(accepted > 100);
}

TEST_CASE("review: a changed index is refused or stays consistent") {
  Rng r(test::seed_or(5));
  size_t accepted = 0;
  for (int round = 0; round < 40'000; ++round) {
    const auto& [name, type] = kDeclared[pick(r, 4)];
    const auto n = static_cast<uint32_t>(1 + pick(r, 70));
    std::vector<std::optional<Value>> column;
    for (uint32_t i = 0; i < n; ++i) column.push_back(pick(r, 5) == 0 ? std::nullopt : std::optional<Value>(typed(r, type)));
    ByteWriter out;
    test::must(FieldIndex::build(type, column)).write(out);
    Bytes bytes = out.take();
    for (size_t k = 1 + pick(r, 2); k > 0; --k) {
      if (pick(r, 2) == 0) bytes[pick(r, bytes.size())] = static_cast<uint8_t>(r());
      else bytes[pick(r, bytes.size())] ^= static_cast<uint8_t>(1U << pick(r, 8));
    }
    if (pick(r, 10) == 0) bytes.resize(pick(r, bytes.size() + 1));
    if (pick(r, 20) == 0) bytes.push_back(0);
    auto back = FieldIndex::read(bytes, type, n);
    if (!back.ok()) {
      REQUIRE(back.status().code() == Code::kDamaged);
      continue;
    }
    ++accepted;
    const FieldIndex& index = back.value();
    const Bitmap here = index.find(leaf(Op::kExists, name, {}));
    Bitmap nulls = index.find(leaf(Op::kEq, name, {null()}));
    nulls &= here;
    REQUIRE(nulls.count() == 0);
    Bitmap order(n);
    const Value w = type == FieldType::kString ? str(kStrings[pick(r, kStrings.size())]) : num(kInts[pick(r, kInts.size())]);
    if (type != FieldType::kBool) {
      Bitmap low = index.find(leaf(Op::kLte, name, {w}));
      const Bitmap high = index.find(leaf(Op::kGt, name, {w}));
      Bitmap both = low;
      both &= high;
      REQUIRE(both.count() == 0);
      low |= high;
      REQUIRE(low == here);
    }
    ByteWriter second;
    index.write(second);
    CHECK(second.take() == bytes);
  }
  MESSAGE("accepted ", accepted);
  CHECK(accepted > 100);
}

TEST_CASE("review: several threads may use one index") {
  Rng r(4);
  std::vector<Bytes> rows;
  std::vector<std::optional<Value>> column;
  for (int i = 0; i < 300; ++i) {
    const Object row = random_row(r);
    rows.push_back(stored(row));
    const auto at = row.find("f");
    column.push_back(at == row.end() ? std::nullopt : std::optional<Value>(at->second));
  }
  const FieldIndex index = test::must(FieldIndex::build(FieldType::kFloat, column));
  std::vector<Filter> filters;
  for (int i = 0; i < 50; ++i) filters.push_back(random_filter(r, 3));
  const auto run = [&] {
    std::vector<Bitmap> found;
    for (const auto& f : filters) {
      found.push_back(find_rows(f, 300, {{"f", &index}}, [&](uint32_t row) { return ByteSpan(rows[row]); }, kGoOn).value().rows);
    }
    return found;
  };
  const auto want = run();
  std::vector<std::vector<Bitmap>> got(4);
  std::vector<std::thread> threads;
  for (auto& g : got) threads.emplace_back([&] { g = run(); });
  for (auto& t : threads) t.join();
  for (const auto& g : got) CHECK(g == want);
}
