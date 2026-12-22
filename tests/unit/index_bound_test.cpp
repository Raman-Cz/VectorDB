// Attacks on the range that the codes give each row. A range that is too narrow by one rounding step
// makes a scan return wrong rows, but only on data that was made for it. This file makes such data.
// An independent reviewer wrote these cases (build/review-index.md, finding 2).
#include <algorithm>
#include <cmath>
#include <limits>

#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::CodeSet;
using index::Hit;
using index::SearchOptions;

namespace {

float steps(float x, int count) {
  const float to = count > 0 ? std::numeric_limits<float>::infinity() : -std::numeric_limits<float>::infinity();
  for (int i = 0; i < std::abs(count); ++i) x = std::nextafter(x, to);
  return x;
}

// Kinds of rows that attack the bound of a range. `base` is one vector for the whole set.
constexpr uint32_t kKinds = 8;
std::vector<double> odd_row(Numbers& numbers, uint32_t kind, const std::vector<double>& base, double size) {
  std::vector<double> v(base.size());
  const auto some = [&]() -> double& { return v[numbers.below(static_cast<uint32_t>(v.size()))]; };
  const double factor = std::pow(10.0, -30 * numbers.uniform());
  for (size_t i = 0; i < v.size(); ++i) {
    switch (kind) {
      case 0: v[i] = size * numbers.normal(); break;
      case 1: {
        const int count = static_cast<int>(numbers.below(7)) - 3;
        v[i] = static_cast<double>(steps(static_cast<float>(base[i]), count));
        break;
      }
      case 2: v[i] = base[i]; break;                                         // copies, some changed below
      case 3: v[i] = 1e-6 * size * numbers.normal(); break;                  // one very large number, below
      case 4: v[i] = factor * size * numbers.normal(); break;                // lengths differ by up to 1e30
      case 5: v[i] = size * (static_cast<double>(numbers.below(3)) - 1); break;  // many equal scores
      case 6: v[i] = base[i] * (1 + 1e-6 * numbers.normal()); break;
      default: v[i] = base[i] * (1 + 1e-3 * numbers.normal()); break;
    }
  }
  if (kind == 2 && numbers.below(2) == 0) some() *= 1 + 1e-7 * numbers.normal();
  if (kind == 3) some() = size * numbers.normal();
  return v;
}

std::vector<float> fit(std::vector<double> v, uint32_t dim, Metric metric) {
  double squares = 0;
  for (const double x : v) squares += x * x;
  const double length = std::sqrt(squares);
  std::vector<float> narrow(v.begin(), v.end());
  if (metric != Metric::kCosine && length > 0.999999e18) {
    for (size_t i = 0; i < v.size(); ++i) narrow[i] = static_cast<float>(v[i] * (0.999999e18 / length));
  }
  Result<std::vector<float>> ready = index::prepare_vector(narrow, dim, metric);
  if (ready.ok()) return std::move(ready).value();
  return must(index::prepare_vector(std::vector<float>(dim, 1.0F), dim, metric));  // length zero for kCosine
}

struct Case {
  Data data;
  uint32_t kind = 0;
  double size = 0;
};

Case odd_case(Numbers& numbers, uint32_t dim, uint32_t count) {
  Case c;
  const Metric metric = kMetrics[numbers.below(3)];
  c.kind = numbers.below(kKinds);
  // Lengths from below the smallest float to the largest accepted length. Often at the edges.
  const double exponents[] = {-46 + 64 * numbers.uniform(), 18.0, -22 + 2 * numbers.normal(), 0.0};
  c.size = std::pow(10.0, exponents[numbers.below(4)]) / std::sqrt(dim);
  std::vector<double> base(dim);
  const bool level = numbers.below(2) == 0;
  for (double& x : base) x = level ? c.size : c.size * numbers.normal();
  c.data = {dim, metric, {}, {}};
  for (uint32_t i = 0; i < count; ++i) {
    const std::vector<float> row = fit(odd_row(numbers, c.kind, base, c.size), dim, metric);
    c.data.rows.insert(c.data.rows.end(), row.begin(), row.end());
  }
  c.data.queries.emplace_back(c.data.rows.begin(), c.data.rows.begin() + dim);
  c.data.queries.push_back(fit(odd_row(numbers, c.kind, base, c.size), dim, metric));
  c.data.queries.push_back(fit(odd_row(numbers, 1, base, c.size), dim, metric));
  c.data.queries.push_back(fit(odd_row(numbers, 4, base, c.size), dim, metric));
  if (metric != Metric::kCosine) c.data.queries.emplace_back(dim, 0.0F);
  return c;
}

// Counts the scans that differ from the reference, with fresh codes and with codes from bytes.
uint32_t differences(Numbers& numbers, const Data& data) {
  ThreadPool pool(0);
  const uint32_t count = data.count();
  const CodeSet codes = CodeSet::build(data.set(), pool);
  ByteWriter out;
  codes.write(out);
  const CodeSet back = must(CodeSet::read(out.span(), count, data.dim, data.metric));
  Bitmap few(count);
  for (uint32_t i = 0; i < 3; ++i) few.set(numbers.below(count));
  Bitmap half(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (numbers.below(2) == 0) half.set(i);
  }
  uint32_t wrong = 0;
  for (const std::vector<float>& query : data.queries) {
    for (const uint32_t k : {1U, 2U, 7U, count - 1, count, count + 1}) {
      SearchOptions options;
      options.k = k;
      const Bitmap* filters[] = {nullptr, &few, &half};
      options.allowed = filters[numbers.below(3)];
      const uint32_t twist = numbers.below(1024);
      if (numbers.below(2) == 0) {
        options.tie_before = [twist](uint32_t a, uint32_t b) { return (a ^ twist) < (b ^ twist); };
      }
      const std::vector<Hit> expected = plain_best(data.set(), query, options);
      for (const CodeSet* used : {&codes, &back, static_cast<const CodeSet*>(nullptr)}) {
        if (!same_hits(must(index::scan(data.set(), used, query, options)).hits, expected)) ++wrong;
      }
    }
  }
  return wrong;
}

#if defined(NDEBUG)
constexpr uint32_t kEffort = 10;  // the optimized build can try more
#else
constexpr uint32_t kEffort = 1;
#endif

}  // namespace

TEST_CASE("a scan with codes agrees with a plain comparison on data made to break the bound") {
  const uint64_t seed = seed_or(7001);
  uint32_t wrong = 0;
  for (uint32_t round = 0; round < 400 * kEffort; ++round) {
    Numbers numbers(seed * 100'000 + round);
    const uint32_t dim = 1 + numbers.below(17);
    const Case c = odd_case(numbers, dim, 20 + numbers.below(100));
    const uint32_t here = differences(numbers, c.data);
    if (here > 0 && wrong == 0) {
      MESSAGE("seed ", seed, " round ", round, " dim ", dim, " kind ", c.kind, " size ", c.size, " ",
              name_of(c.data.metric));
    }
    wrong += here;
  }
  CHECK(wrong == 0);
}

TEST_CASE("a scan with codes is exact for 8,192 numbers in a vector") {
  const uint64_t seed = seed_or(7002);
  uint32_t wrong = 0;
  for (uint32_t round = 0; round < 12 * kEffort; ++round) {
    Numbers numbers(seed * 100'000 + round);
    wrong += differences(numbers, odd_case(numbers, 8192 - numbers.below(2), 16).data);
  }
  CHECK(wrong == 0);
}

// The codes of these rows are exact, and the distances differ by less than a float can hold. So
// only the margin for the kernel and the root separates the ranges.
TEST_CASE("l2 distances that are equal as floats but not as numbers") {
  constexpr uint32_t kDim = 8192;
  uint32_t wrong = 0;
  for (uint32_t round = 0; round < 2 * kEffort; ++round) {
    Numbers numbers(seed_or(7003) + round);
    Data data{kDim, Metric::kL2, {}, {}};
    for (uint32_t pair = 0; pair < 30; ++pair) {
      std::vector<float> row(kDim);
      for (float& x : row) x = static_cast<float>(static_cast<int>(numbers.below(255)) - 127);
      row[0] = 127;
      if (pair > 0 && pair % 3 != 0) {  // close to the row before it: a few numbers differ by 1
        const size_t before = data.rows.size() - kDim * 2;
        std::copy_n(data.rows.begin() + static_cast<long>(before), kDim, row.begin());
        for (int i = 0; i < 4; ++i) {
          float& x = row[1 + numbers.below(kDim - 1)];
          x += x > 0 ? -1.0F : 1.0F;
        }
      }
      data.rows.insert(data.rows.end(), row.begin(), row.end());
      for (const float x : row) data.rows.push_back(-x);  // the mean stays zero
    }
    for (int i = 0; i < 4; ++i) {
      std::vector<float> query(kDim);
      for (float& x : query) x = static_cast<float>(static_cast<int>(numbers.below(255)) - 127);
      query[0] = 127;
      data.queries.push_back(query);
    }
    wrong += differences(numbers, data);
  }
  CHECK(wrong == 0);
}

// The codes of these rows are exact and the query points along (1, 1, ...). All products in the
// kernel are nearly equal, so each addition can round to the same side and the errors add up to
// far more than on random data. The rows differ by less than that. Only the margin G is left.
TEST_CASE("a kernel whose rounding always goes to one side") {
  constexpr uint32_t kDim = 8192;
  const uint64_t seed = seed_or(7007);
  for (const Metric metric : {Metric::kL2, Metric::kDot}) {
    CAPTURE(name_of(metric));
    uint32_t wrong = 0;
    for (uint32_t round = 0; round < 15 * kEffort; ++round) {
      Numbers numbers(seed * 100'000 + round);
      const float step = std::ldexp(1.0F, -11 - static_cast<int>(numbers.below(7)));
      Data data{kDim, metric, {}, {}};
      for (uint32_t pair = 0; pair < 20; ++pair) {
        std::vector<float> code(kDim);
        for (float& c : code) c = static_cast<float>(static_cast<int>(numbers.below(255)) - 127);
        code[pair] = 127;
        for (const float sign : {1.0F, -1.0F}) {
          for (const float c : code) data.rows.push_back((metric == Metric::kDot ? 1000.0F : 0.0F) + sign * c * step);
        }
      }
      data.queries.emplace_back(kDim, 127 * static_cast<float>(1024 + numbers.below(1024)) * 0x1p-10F);
      wrong += differences(numbers, data);
    }
    CHECK(wrong == 0);
  }
}
