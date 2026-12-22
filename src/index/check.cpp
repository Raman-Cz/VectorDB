#include "index/check.h"

#include <string>

#include "base/plant.h"

namespace vw::index {

Status check_codes(const VectorSet& vectors, const CodeSet& codes) {
  if (codes.count != vectors.count || codes.dim != vectors.dim || codes.metric != vectors.metric) {
    return invalid("the codes have " + std::to_string(codes.count) + " rows of " + std::to_string(codes.dim) +
                   " numbers, the vectors have " + std::to_string(vectors.count) + " rows of " +
                   std::to_string(vectors.dim) + ", or the metrics differ");
  }
  return {};
}

Status check_search(const VectorSet& vectors, const CodeSet* codes, std::span<const float> query,
                    const SearchOptions& options) {
  if (query.size() != vectors.dim && !VW_PLANT("index.query_length_not_checked")) {
    return invalid("the query has " + std::to_string(query.size()) + " numbers, but the vectors have " +
                   std::to_string(vectors.dim));
  }
  if (codes != nullptr) VW_TRY(check_codes(vectors, *codes));
  if (options.allowed != nullptr && options.allowed->size() != vectors.count) {
    return invalid("the filter covers " + std::to_string(options.allowed->size()) + " rows, but there are " +
                   std::to_string(vectors.count));
  }
  return {};
}

}  // namespace vw::index
