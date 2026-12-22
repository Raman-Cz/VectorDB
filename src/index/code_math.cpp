#include "index/code_math.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace vw::index {
namespace {

// 64-bit sums of up to 8,192 squares are wrong by less than 1e-12 of their value.
constexpr double kSumSlack = 1 + 1e-10;
// v itself is a rounded difference of two floats: wrong by at most 2^-53 of its value.
constexpr double kInputSlack = 1e-15;

}  // namespace

float round_up(double value) {
  return std::nextafter(static_cast<float>(value), std::numeric_limits<float>::infinity());
}

CodeFacts encode(std::span<const double> v, int8_t* codes) {
  double largest = 0;
  double squares = 0;
  for (const double x : v) {
    largest = std::max(largest, std::abs(x));
    squares += x * x;
  }
  CodeFacts facts;
  facts.length = std::sqrt(squares) * kSumSlack;
  facts.scale = static_cast<float>(largest / 127);
  if (facts.scale == 0) {  // all numbers are zero, or too small for a float
    std::fill_n(codes, v.size(), int8_t{0});
    facts.error = facts.length;
    return facts;
  }
  const double scale = facts.scale;
  double error = 0;
  double code_squares = 0;
  for (size_t i = 0; i < v.size(); ++i) {
    // In this order of arguments min() turns NaN into 127. Only a damaged file can hold NaN, and
    // the conversion of NaN to an integer is undefined.
    const double code = std::max(-127.0, std::min(127.0, std::nearbyint(v[i] / scale)));
    codes[i] = static_cast<int8_t>(code);
    const double rest = v[i] - scale * code;  // scale * code is exact: 24 + 7 bits
    error += rest * rest;
    code_squares += code * code;
  }
  facts.error = std::sqrt(error) * kSumSlack + facts.length * kInputSlack;
  facts.code_length = scale * std::sqrt(code_squares) * kSumSlack;
  return facts;
}

QueryCodes::QueryCodes(const CodeSet& set, std::span<const float> query) : codes(set.dim) {
  std::vector<double> v(query.begin(), query.end());
  for (size_t i = 0; i < v.size(); ++i) {
    if (set.metric == Metric::kDot) {
      mean_product += v[i] * static_cast<double>(set.mean[i]);
    } else {
      v[i] -= static_cast<double>(set.mean[i]);
    }
  }
  facts = encode(v, codes.data());
}

}  // namespace vw::index
