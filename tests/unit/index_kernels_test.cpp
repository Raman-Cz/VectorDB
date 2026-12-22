#include "index/kernels.h"

#include <limits>

#include "index_test_data.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("the code kernel gives the same integer as the plain loop at every length") {
  Numbers numbers(seed_or(1));
  for (uint32_t dim = 0; dim <= 130; ++dim) {
    std::vector<int8_t> a(dim);
    std::vector<int8_t> b(dim);
    for (uint32_t i = 0; i < dim; ++i) {
      a[i] = static_cast<int8_t>(static_cast<int>(numbers.below(256)) - 128);
      b[i] = static_cast<int8_t>(static_cast<int>(numbers.below(256)) - 128);
    }
    CHECK(index::dot(a.data(), b.data(), dim) == index::portable::dot(a.data(), b.data(), dim));
  }
  // The largest vector that the API accepts, with the largest numbers that a damaged file can hold.
  const std::vector<int8_t> lowest(8192, int8_t{-128});
  CHECK(index::dot(lowest.data(), lowest.data(), lowest.size()) == 8192 * 128 * 128);
}

TEST_CASE("the float kernels stay within their rounding bound at every length") {
  Numbers numbers(seed_or(2));
  for (uint32_t dim = 1; dim <= 130; ++dim) {
    CAPTURE(dim);
    for (int round = 0; round < 20; ++round) {
      std::vector<float> a(dim);
      std::vector<float> b(dim);
      double product = 0;
      double products = 0;
      double squares = 0;
      for (uint32_t i = 0; i < dim; ++i) {
        a[i] = static_cast<float>(1000 + numbers.normal());
        b[i] = static_cast<float>(numbers.normal());
        const double x = static_cast<double>(a[i]);
        const double y = static_cast<double>(b[i]);
        product += x * y;
        products += std::abs(x * y);
        squares += (x - y) * (x - y);
      }
      const double bound = index::rounding_factor(dim);
      const auto wide = [](float x) { return static_cast<double>(x); };
      CHECK(std::abs(wide(index::dot(a.data(), b.data(), dim)) - product) <= bound * products);
      CHECK(std::abs(wide(index::portable::dot(a.data(), b.data(), dim)) - product) <= bound * products);
      CHECK(std::abs(wide(index::squared_distance(a.data(), b.data(), dim)) - squares) <= bound * squares);
      CHECK(std::abs(wide(index::portable::squared_distance(a.data(), b.data(), dim)) - squares) <= bound * squares);
    }
  }
}

TEST_CASE("prepare_vector refuses vectors that would give infinite or undefined scores") {
  const float inf = std::numeric_limits<float>::infinity();
  const float nan = std::numeric_limits<float>::quiet_NaN();
  for (const Metric metric : {Metric::kCosine, Metric::kDot, Metric::kL2}) {
    CAPTURE(name_of(metric));
    const auto prepare = [&](std::vector<float> v) {
      return index::prepare_vector(v, static_cast<uint32_t>(v.size()), metric).status();
    };
    check_refused(prepare({}), Code::kInvalidArgument, "at least one number");
    check_refused(prepare({1, nan}), Code::kInvalidArgument, "number 1 of the vector is not finite");
    check_refused(prepare({inf, 1}), Code::kInvalidArgument, "number 0 of the vector is not finite");
    CHECK_CODE(prepare({1, 2}), Code::kOk);
    if (metric == Metric::kCosine) {
      check_refused(prepare({0, 0}), Code::kInvalidArgument, "length zero");
      CHECK_CODE(prepare({8e17F, 8e17F}), Code::kOk);
    } else {
      CHECK_CODE(prepare({0, 0}), Code::kOk);
      check_refused(prepare({8e17F, 8e17F}), Code::kInvalidArgument, "longer than 1e18");
    }
    CHECK_CODE(prepare({1e18F * 0.99F}), Code::kOk);
  }
}

TEST_CASE("cosine vectors get length one, also when a float length would be zero or infinite") {
  for (const float size : {1e-45F, 1e-23F, 1.0F, 1e20F, 3e38F}) {
    CAPTURE(size);
    const std::vector<float> unit = must(index::prepare_vector(std::vector<float>(4, size), 4, Metric::kCosine));
    for (const float x : unit) CHECK(x == doctest::Approx(0.5));
  }
  const std::vector<float> kept = must(index::prepare_vector(std::vector<float>{3, 4}, 2, Metric::kL2));
  CHECK(kept == std::vector<float>{3, 4});
}

TEST_CASE("a vector that was prepared before stays the same to the last bit") {
  std::mt19937_64 random(1);
  std::uniform_real_distribution<float> number(-1, 1);
  for (const uint32_t dim : {1U, 2U, 3U, 4U, 8U, 100U}) {
    CAPTURE(dim);
    for (int i = 0; i < 2000; ++i) {
      std::vector<float> vector(dim);
      for (float& value : vector) value = number(random);
      const auto once = prepare_vector(vector, dim, Metric::kCosine);
      REQUIRE(once.ok());
      const auto twice = prepare_vector(once.value(), dim, Metric::kCosine);
      REQUIRE(twice.ok());
      REQUIRE(once.value() == twice.value());
    }
  }
}

TEST_CASE("prepare_vector names both numbers when the dimension is wrong") {
  for (const size_t size : {size_t{0}, size_t{2}, size_t{4}, size_t{30}}) {
    const Status status = index::prepare_vector(std::vector<float>(size, 1.0F), 3, Metric::kDot).status();
    check_refused(status, Code::kInvalidArgument, "has " + std::to_string(size) + " numbers, but the field needs 3");
  }
}

TEST_CASE("check_vectors accepts every vector that prepare_vector makes") {
  Numbers numbers(seed_or(81));
  for (const uint32_t dim : {1U, 2U, 3U, 7U, 50U, 768U, 8192U}) {
    for (int round = 0; round < 40; ++round) {
      std::vector<float> v(dim);
      // From below the smallest normal float to near the largest one, with equal and with random numbers.
      const double size = std::pow(10.0, -44 + 60 * numbers.uniform()) / std::sqrt(dim);
      const bool level = round % 4 == 0;
      for (float& x : v) x = static_cast<float>(size * (level ? 1.0 : numbers.normal()));
      v[0] = v[0] == 0 ? 1e-44F : v[0];
      for (const Metric metric : kMetrics) {
        const std::vector<float> ready = must(index::prepare_vector(v, dim, metric));
        CHECK_CODE(index::check_vectors({ready.data(), 1, dim, metric}), Code::kOk);
      }
    }
  }
  CHECK_CODE(index::check_vectors({nullptr, 0, 5, Metric::kCosine}), Code::kOk);
}

TEST_CASE("check_vectors names the first damaged vector") {
  const float inf = std::numeric_limits<float>::infinity();
  const float nan = std::numeric_limits<float>::quiet_NaN();
  for (const Metric metric : kMetrics) {
    const Data good = make_data(shapes::random, 200, 0, 11, metric, seed_or(82));
    REQUIRE_OK(index::check_vectors(good.set()));
    for (const float value : {nan, inf, -inf}) {
      for (const size_t at : {size_t{0}, size_t{37 * 11 + 9}, size_t{199 * 11 + 10}}) {
        Data bad = good;
        bad.rows[at] = value;
        bad.rows.back() = nan;
        check_refused(index::check_vectors(bad.set()), Code::kDamaged,
                      "vector " + std::to_string(at / 11) + " has a number that is not finite");
      }
    }
    Data bad = good;
    bad.rows[5 * 11] = 1.1e18F;
    check_refused(index::check_vectors(bad.set()), Code::kDamaged,
                  metric == Metric::kCosine ? "vector 5 does not have the length 1" : "vector 5 is longer than 1e18");
  }
}

TEST_CASE("check_vectors allows a cosine vector only a very small error of its length") {
  const std::vector<float> good = {1.0F, 0.0F};
  const auto status = [&](float x) {
    const std::vector<float> v = {x, 0.0F};
    return index::check_vectors({v.data(), 1, 2, Metric::kCosine});
  };
  CHECK_CODE(status(1.0F), Code::kOk);
  CHECK_CODE(status(1.0F - 0x1p-24F), Code::kOk);  // the next float, as rounding can give it
  check_refused(status(1.0F + 0x1p-22F), Code::kDamaged, "does not have the length 1");
  check_refused(status(1.0F + 0x1p-21F), Code::kDamaged, "does not have the length 1");
  check_refused(status(1.0F - 0x1p-21F), Code::kDamaged, "does not have the length 1");
  check_refused(status(0.0F), Code::kDamaged, "does not have the length 1");
}
