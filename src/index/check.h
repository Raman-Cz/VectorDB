// The checks at the entry of the module.
// Promise: after an ok status, no kernel can read outside the query, the codes or the filter.
// The kernels themselves check nothing, because they run once for each row.
#pragma once

#include <span>

#include "index/index.h"

namespace vw::index {

Status check_codes(const VectorSet& vectors, const CodeSet& codes);

// `codes` may be null.
Status check_search(const VectorSet& vectors, const CodeSet* codes, std::span<const float> query,
                    const SearchOptions& options);

}  // namespace vw::index
