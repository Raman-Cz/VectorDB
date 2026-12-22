#include <cstring>
#include <limits>

#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::CodeSet;

namespace {

// Where each part of the stored form starts.
struct Layout {
  size_t mean = 14;
  size_t scales;
  size_t errors;
  size_t lengths;
  size_t codes;
  explicit Layout(const CodeSet& set)
      : scales(mean + 4 * set.dim), errors(scales + 4 * set.count), lengths(errors + 4 * set.count),
        codes(lengths + 4 * set.count) {}
};

Bytes bytes_of_codes(const CodeSet& set) {
  ByteWriter out;
  set.write(out);
  return out.take();
}

}  // namespace

TEST_CASE("the stored error is never below the true error of the code") {
  ThreadPool pool(0);
  for (const Shape& shape : {Shape(shapes::random), Shape(shapes::city), Shape(shapes::uneven_lengths),
                             Shape(shapes::all_equal), Shape(shapes::tiny), Shape(shapes::huge)}) {
    const Data data = make_data(shape, 300, 0, 13, Metric::kL2, seed_or(21));
    const CodeSet set = CodeSet::build(data.set(), pool);
    for (uint32_t slot = 0; slot < set.count; ++slot) {
      double error = 0;
      double length = 0;
      double size = 0;
      for (uint32_t i = 0; i < set.dim; ++i) {
        const double centred = static_cast<double>(data.set().at(slot)[i]) - static_cast<double>(set.mean[i]);
        const double coded = static_cast<double>(set.scales[slot]) * set.codes[slot * set.dim + i];
        error += (centred - coded) * (centred - coded);
        length += coded * coded;
        size += centred * centred;
      }
      CHECK(static_cast<double>(set.errors[slot]) >= std::sqrt(error));
      CHECK(static_cast<double>(set.lengths[slot]) >= std::sqrt(length));
      CHECK(static_cast<double>(set.lengths[slot]) <= std::sqrt(length) * 1.000001 + 1e-44);
      // The largest number has the code 127, so each number is wrong by at most half a step.
      CHECK(static_cast<double>(set.errors[slot]) <= std::sqrt(size) * std::sqrt(13.0) / 253 + 1e-44);
    }
  }
}

TEST_CASE("the number of threads does not change the codes") {
  const Data data = make_data(shapes::random, 5000, 0, 8, Metric::kDot, seed_or(22));
  ThreadPool alone(0);
  ThreadPool several(3);
  CHECK(bytes_of_codes(CodeSet::build(data.set(), alone)) == bytes_of_codes(CodeSet::build(data.set(), several)));
}

TEST_CASE("codes survive a round trip through bytes") {
  ThreadPool pool(0);
  for (const uint32_t count : {0U, 1U, 70U}) {
    const Data data = make_data(shapes::random, count, 0, 9, Metric::kCosine, seed_or(23));
    const CodeSet set = CodeSet::build(data.set(), pool);
    const Bytes bytes = bytes_of_codes(set);
    const CodeSet back = must(CodeSet::read(bytes, count, 9, Metric::kCosine));
    CHECK(bytes_of_codes(back) == bytes);
    CHECK(back.codes == set.codes);
    CHECK(back.errors == set.errors);
    CHECK(back.memory_bytes() == 9 * 4 + count * (9 + 3 * 4));
  }
}

TEST_CASE("the checksum of codes changes with every part of them") {
  ThreadPool pool(0);
  const Data data = make_data(shapes::random, 20, 0, 5, Metric::kCosine, seed_or(27));
  const CodeSet set = CodeSet::build(data.set(), pool);
  CHECK(must(CodeSet::read(bytes_of_codes(set), 20, 5, Metric::kCosine)).checksum() == set.checksum());
  uint32_t same = 0;
  const auto try_change = [&](auto change) {
    CodeSet other = set;
    change(other);
    if (other.checksum() == set.checksum()) ++same;
  };
  try_change([](CodeSet& s) { s.unit_error += 1; });
  try_change([](CodeSet& s) { s.mean[4] += 1; });
  try_change([](CodeSet& s) { s.scales[19] += 1; });
  try_change([](CodeSet& s) { s.errors[0] += 1; });
  try_change([](CodeSet& s) { s.lengths[7] += 1; });
  try_change([](CodeSet& s) { s.codes[99] ^= 1; });
  CHECK(same == 0);
}

TEST_CASE("codes that were cut, extended or belong to other data are refused") {
  ThreadPool pool(0);
  const Data data = make_data(shapes::random, 20, 0, 5, Metric::kDot, seed_or(24));
  const CodeSet set = CodeSet::build(data.set(), pool);
  const Bytes bytes = bytes_of_codes(set);
  for (size_t size = 0; size < bytes.size(); ++size) {
    // A copy of exactly this size, so that the memory checker sees every read behind the end.
    const Bytes cut(bytes.begin(), bytes.begin() + static_cast<long>(size));
    check_refused(CodeSet::read(cut, 20, 5, Metric::kDot).status(), Code::kDamaged,
                  size < Layout(set).mean ? "too short" : "wrong size");
  }
  Bytes longer = bytes;
  longer.push_back(0);
  check_refused(CodeSet::read(longer, 20, 5, Metric::kDot).status(), Code::kDamaged, "wrong size");
  check_refused(CodeSet::read(bytes, 21, 5, Metric::kDot).status(), Code::kDamaged, "does not match");
  check_refused(CodeSet::read(bytes, 20, 6, Metric::kDot).status(), Code::kDamaged, "does not match");
  check_refused(CodeSet::read(bytes, 20, 5, Metric::kL2).status(), Code::kDamaged, "does not match");
  CHECK_CODE(CodeSet::read(bytes, 20, 5, Metric::kDot).status(), Code::kOk);
}

TEST_CASE("codes with a number outside its range are refused") {
  ThreadPool pool(0);
  const Data data = make_data(shapes::random, 20, 0, 5, Metric::kDot, seed_or(25));
  const CodeSet set = CodeSet::build(data.set(), pool);
  const Bytes bytes = bytes_of_codes(set);
  const Layout at(set);
  const float inf = std::numeric_limits<float>::infinity();
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const auto with = [&](size_t position, float value) {
    Bytes changed = bytes;
    std::memcpy(changed.data() + position, &value, sizeof(value));
    return CodeSet::read(changed, 20, 5, Metric::kDot).status();
  };
  for (const size_t part : {at.scales, at.errors, at.lengths}) {
    for (const size_t row : {size_t{0}, size_t{19}}) {
      for (const float value : {inf, -inf, nan, -1.0F, 1e19F}) {
        CAPTURE(value);
        check_refused(with(part + 4 * row, value), Code::kDamaged, "outside its range");
      }
    }
  }
  for (const float value : {inf, -inf, nan, 5e18F, -5e18F}) {
    check_refused(with(at.mean + 16, value), Code::kDamaged, "outside its range");
  }
  CHECK_CODE(with(at.mean + 16, 4e18F), Code::kOk);  // the largest number that a segment can hold
  for (const float value : {inf, nan, -1.0F}) {  // unit error
    check_refused(with(at.mean - 4, value), Code::kDamaged, "outside its range");
  }
  Bytes version = bytes;
  version[0] = 2;
  check_refused(CodeSet::read(version, 20, 5, Metric::kDot).status(), Code::kDamaged, "unknown version");
}

TEST_CASE("changed codes never make a scan read outside its data") {
  ThreadPool pool(0);
  Numbers numbers(seed_or(26));
  for (const Metric metric : {Metric::kDot, Metric::kL2}) {
    const Data data = make_data(shapes::random, 100, 2, 7, metric, seed_or(26));
    const Bytes bytes = bytes_of_codes(CodeSet::build(data.set(), pool));
    int accepted = 0;
    for (int round = 0; round < 1000; ++round) {
      Bytes changed = bytes;
      for (int i = 0; i < 3; ++i) {
        changed[numbers.below(static_cast<uint32_t>(bytes.size()))] = static_cast<uint8_t>(numbers.below(256));
      }
      const Result<CodeSet> read = CodeSet::read(changed, 100, 7, metric);
      if (!read.ok()) continue;
      ++accepted;
      const index::SearchResult result = must(index::scan(data.set(), &read.value(), data.queries[0], {}));
      CHECK(result.hits.size() == 10);
    }
    CHECK(accepted > 100);
  }
}

TEST_CASE("code files with allowed but wrong numbers end in a result, for a scan, a walk and a build") {
#if defined(NDEBUG)
  constexpr uint32_t kRounds = 1000;  // the optimized build can try more
#else
  constexpr uint32_t kRounds = 100;
#endif
  const uint64_t seed = seed_or(7005);
  ThreadPool pool(0);
  uint32_t accepted = 0;
  uint32_t bad = 0;
  for (uint32_t round = 0; round < kRounds; ++round) {
    Numbers numbers(seed * 100'000 + round);
    const Metric metric = kMetrics[numbers.below(3)];
    const uint32_t dim = 1 + numbers.below(20);
    const Data data = make_data(shapes::random, 80, 1, dim, metric, round);
    CodeSet codes = CodeSet::build(data.set(), pool);
    const index::Graph graph = must(index::Graph::build(data.set(), codes, {}, pool));
    const float odd[] = {0.0F, 1e-45F, 1e-30F, 4e18F, 1.0F, std::numeric_limits<float>::denorm_min(), 1e10F};
    const auto change = [&](std::vector<float>& list, bool negative) {
      const bool all = numbers.below(3) == 0;
      const float same = odd[numbers.below(7)];
      for (float& x : list) {
        if (all) x = same;
        if (!all && numbers.below(5) == 0) x = odd[numbers.below(7)];
        if (negative && numbers.below(2) == 0) x = -x;
      }
    };
    if (numbers.below(2) == 0) change(codes.mean, true);
    if (numbers.below(2) == 0) change(codes.scales, false);
    if (numbers.below(2) == 0) change(codes.errors, false);
    if (numbers.below(2) == 0) change(codes.lengths, false);
    if (numbers.below(2) == 0) codes.unit_error = odd[numbers.below(7)];
    if (numbers.below(2) == 0) std::fill(codes.codes.begin(), codes.codes.end(), int8_t{-128});
    ByteWriter out;
    codes.write(out);
    const Result<CodeSet> read = CodeSet::read(out.span(), 80, dim, metric);
    if (!read.ok()) continue;
    ++accepted;
    for (const uint32_t k : {1U, 10U, 79U, 80U, UINT32_MAX}) {
      index::SearchOptions options;
      options.k = k;
      const Result<index::SearchResult> scanned = index::scan(data.set(), &read.value(), data.queries[0], options);
      const Result<index::SearchResult> walked =
          index::search_graph(graph, data.set(), read.value(), data.queries[0], 20, kNoLimit, options);
      if (!scanned.ok() || scanned->hits.size() > k || !walked.ok() || walked->hits.size() > k) ++bad;
    }
    if (!index::Graph::build(data.set(), read.value(), {}, pool).ok()) ++bad;
  }
  CHECK(accepted == kRounds);
  CHECK(bad == 0);
}
