#include <cmath>
#include <string>

#include "base/plant.h"
#include "index/index.h"
#include "index/kernels.h"

namespace vw::index {
namespace {

// The square of a longer vector, or the product of two, could leave the range of a float.
constexpr double kMaxLength = 1e18;

// How far |x|^2 of a unit vector may be from 1. prepare_vector divides by the length in 64-bit and
// rounds each number once to a float, which changes it by at most 2^-24 of its value. So |x| changes
// by at most 2^-24, and |x|^2 by at most 2^-23 + 2^-48. Numbers below the smallest float and the
// 64-bit arithmetic add less than 2^-38 for 8,192 numbers. The limit here is twice the largest part.
constexpr double kUnitTolerance = 0x1p-22;

}  // namespace

Result<std::vector<float>> prepare_vector(std::span<const float> input, uint32_t dim, Metric metric) {
  if (input.size() != dim) {
    return invalid("the vector has " + std::to_string(input.size()) + " numbers, but the field needs " +
                   std::to_string(dim));
  }
  if (input.empty()) return invalid("a vector needs at least one number");
  for (size_t i = 0; i < input.size(); ++i) {
    if (!std::isfinite(input[i])) return invalid("number " + std::to_string(i) + " of the vector is not finite");
  }
  const double squares = sum_of_squares(input.data(), input.size());
  const double length = std::sqrt(squares);
  std::vector<float> result(input.begin(), input.end());
  if (metric != Metric::kCosine) {
    if (length > kMaxLength) return invalid("the vector is longer than 1e18");
    return result;
  }
  if (length == 0) return invalid("a vector of length zero has no direction, so cosine cannot compare it");
  // A stored vector that comes back, for example in a salvage, stays the same to the last bit.
  if (std::abs(squares - 1) <= kUnitTolerance && !VW_PLANT("index.unit_vector_changed")) return result;
  for (float& number : result) number = static_cast<float>(static_cast<double>(number) / length);
  return result;
}

Status check_vectors(const VectorSet& vectors) {
  if (VW_PLANT("index.vectors_not_checked")) return {};
  for (uint32_t slot = 0; slot < vectors.count; ++slot) {
    const double squares = sum_of_squares(vectors.at(slot), vectors.dim);
    const char* problem = nullptr;
    if (!std::isfinite(squares)) {
      problem = " has a number that is not finite";
    } else if (vectors.metric == Metric::kCosine) {
      if (std::abs(squares - 1) > kUnitTolerance) problem = " does not have the length 1";
    } else if (std::sqrt(squares) > kMaxLength) {
      problem = " is longer than 1e18";
    }
    if (problem != nullptr) return damaged("vector " + std::to_string(slot) + problem);
  }
  return {};
}

}  // namespace vw::index
