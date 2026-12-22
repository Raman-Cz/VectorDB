#include <cmath>
#include <string>

#include "index/index.h"

namespace vw::index {
namespace {

// The square of a longer vector, or the product of two, could leave the range of a float.
constexpr double kMaxLength = 1e18;

}  // namespace

Result<std::vector<float>> prepare_vector(std::span<const float> input, uint32_t dim, Metric metric) {
  if (input.size() != dim) {
    return invalid("the vector has " + std::to_string(input.size()) + " numbers, but the field needs " +
                   std::to_string(dim));
  }
  if (input.empty()) return invalid("a vector needs at least one number");
  double squares = 0;  // the largest float squared, 8,192 times, is far inside the range of a double
  for (size_t i = 0; i < input.size(); ++i) {
    if (!std::isfinite(input[i])) return invalid("number " + std::to_string(i) + " of the vector is not finite");
    squares += static_cast<double>(input[i]) * static_cast<double>(input[i]);
  }
  const double length = std::sqrt(squares);
  std::vector<float> result(input.begin(), input.end());
  if (metric != Metric::kCosine) {
    if (length > kMaxLength) return invalid("the vector is longer than 1e18");
    return result;
  }
  if (length == 0) return invalid("a vector of length zero has no direction, so cosine cannot compare it");
  for (float& number : result) number = static_cast<float>(static_cast<double>(number) / length);
  return result;
}

}  // namespace vw::index
