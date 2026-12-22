#include <algorithm>
#include <array>
#include <cmath>
#include <string>

#include "base/check.h"
#include "base/checksum.h"
#include "index/byte_arrays.h"
#include "index/code_math.h"
#include "index/index.h"
#include "index/kernels.h"

namespace vw::index {
namespace {

constexpr uint8_t kVersion = 1;
constexpr uint64_t kGrain = 1024;  // rows that one thread encodes in one go
// No vector is longer than 1e18, so nothing that is derived from two of them passes this number.
// Below it, products of these numbers cannot turn into NaN in the graph walk.
constexpr float kLargest = 4e18F;

// The mean of all rows. The sums of fixed parts are added in a fixed order, so the number of
// threads does not change the result.
std::vector<float> mean_of(const VectorSet& vectors, ThreadPool& pool) {
  if (vectors.count == 0) return std::vector<float>(vectors.dim);
  const uint64_t grain = std::max<uint64_t>(vectors.count / 32 + 1, 1024);
  std::vector<std::vector<double>> sums((vectors.count + grain - 1) / grain);
  pool.parallel_for(vectors.count, grain, [&](uint64_t begin, uint64_t end) {
    std::vector<double> sum(vectors.dim);
    for (uint64_t slot = begin; slot < end; ++slot) {
      const float* row = vectors.at(static_cast<uint32_t>(slot));
      for (size_t i = 0; i < sum.size(); ++i) sum[i] += static_cast<double>(row[i]);
    }
    sums[begin / grain] = std::move(sum);
  });
  std::vector<float> mean(vectors.dim);
  for (size_t i = 0; i < mean.size(); ++i) {
    double total = 0;
    for (const std::vector<double>& sum : sums) total += sum[i];
    mean[i] = static_cast<float>(total / vectors.count);
  }
  return mean;
}

// How far |x|^2 of a unit vector is from 1. The float numbers of a unit vector are rounded.
double unit_error_of(const float* row, uint32_t dim) {
  const double squares = sum_of_squares(row, dim);
  return std::abs(squares - 1) + 1e-11 * squares;  // the second part is for the rounding of this sum
}

bool all_lengths(const std::vector<float>& values) {
  // A comparison with NaN is false, so NaN fails here too.
  return std::all_of(values.begin(), values.end(), [](float v) { return v >= 0 && v <= kLargest; });
}

}  // namespace

CodeSet CodeSet::build(const VectorSet& vectors, ThreadPool& pool) {
  VW_CHECK(vectors.dim > 0 && (vectors.count == 0 || vectors.data != nullptr));
  CodeSet set;
  set.count = vectors.count;
  set.dim = vectors.dim;
  set.metric = vectors.metric;
  set.mean = mean_of(vectors, pool);
  set.codes.resize(static_cast<size_t>(set.count) * set.dim);
  set.scales.resize(set.count);
  set.errors.resize(set.count);
  set.lengths.resize(set.count);
  std::vector<double> unit_errors(set.count / kGrain + 1);
  pool.parallel_for(set.count, kGrain, [&](uint64_t begin, uint64_t end) {
    std::vector<double> centred(set.dim);
    for (uint64_t slot = begin; slot < end; ++slot) {
      const float* row = vectors.at(static_cast<uint32_t>(slot));
      for (size_t i = 0; i < centred.size(); ++i) {
        centred[i] = static_cast<double>(row[i]) - static_cast<double>(set.mean[i]);
      }
      const CodeFacts facts = encode(centred, set.codes.data() + slot * set.dim);
      set.scales[slot] = facts.scale;
      set.errors[slot] = round_up(facts.error);
      set.lengths[slot] = round_up(facts.code_length);
      double& unit_error = unit_errors[begin / kGrain];
      if (set.metric == Metric::kCosine) unit_error = std::max(unit_error, unit_error_of(row, set.dim));
    }
  });
  set.unit_error = round_up(*std::max_element(unit_errors.begin(), unit_errors.end()));
  return set;
}

void CodeSet::write(ByteWriter& out) const {
  out.put(kVersion);
  out.put(static_cast<uint8_t>(metric));
  out.put(count);
  out.put(dim);
  out.put(unit_error);
  put_array<float>(out, mean);
  put_array<float>(out, scales);
  put_array<float>(out, errors);
  put_array<float>(out, lengths);
  put_array<int8_t>(out, codes);
}

Result<CodeSet> CodeSet::read(ByteSpan bytes, uint32_t count, uint32_t dim, Metric metric) {
  ByteReader in(bytes);
  const uint8_t version = in.get<uint8_t>();
  if (in.ok() && version != kVersion) return damaged("codes: unknown version " + std::to_string(version));
  const uint8_t stored_metric = in.get<uint8_t>();
  const uint32_t stored_count = in.get<uint32_t>();
  const uint32_t stored_dim = in.get<uint32_t>();
  const float unit_error = in.get<float>();
  if (!in.ok()) return damaged("codes: too short");
  if (stored_metric != static_cast<uint8_t>(metric) || stored_count != count || stored_dim != dim) {
    return damaged("codes: metric, row count or dimension does not match the segment");
  }
  CodeSet set;
  set.count = count;
  set.dim = dim;
  set.metric = metric;
  set.unit_error = unit_error;
  set.mean = get_array<float>(in, dim);
  set.scales = get_array<float>(in, count);
  set.errors = get_array<float>(in, count);
  set.lengths = get_array<float>(in, count);
  set.codes = get_array<int8_t>(in, static_cast<uint64_t>(count) * dim);
  if (!in.at_end()) return damaged("codes: wrong size");
  const bool mean_ok =
      std::all_of(set.mean.begin(), set.mean.end(), [](float v) { return std::abs(v) <= kLargest; });
  const bool rows_ok = all_lengths(set.scales) && all_lengths(set.errors) && all_lengths(set.lengths);
  if (!mean_ok || !rows_ok || !all_lengths({unit_error})) {
    return damaged("codes: a mean, scale, error or length is outside its range");
  }
  return set;
}

uint32_t CodeSet::checksum() const {
  uint32_t sum = 0;
  const auto add = [&sum](const auto& list) {
    sum = crc32c({reinterpret_cast<const uint8_t*>(list.data()), list.size() * sizeof(list[0])}, sum);
  };
  add(std::array{unit_error});
  for (const std::vector<float>* list : {&mean, &scales, &errors, &lengths}) add(*list);
  add(codes);
  return sum;
}

uint64_t CodeSet::memory_bytes() const {
  return codes.size() + sizeof(float) * (mean.size() + scales.size() + errors.size() + lengths.size());
}

}  // namespace vw::index
