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

TEST_CASE("prepare_vector names both numbers when the dimension is wrong") {
  for (const size_t size : {size_t{0}, size_t{2}, size_t{4}, size_t{30}}) {
    const Status status = index::prepare_vector(std::vector<float>(size, 1.0F), 3, Metric::kDot).status();
    check_refused(status, Code::kInvalidArgument, "has " + std::to_string(size) + " numbers, but the field needs 3");
  }
}
