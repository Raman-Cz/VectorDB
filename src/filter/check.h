// Checks that metadata, filters and stored bytes share.
// Promise: recursion never goes deeper than kMaxDepth levels.
// Design: docs/API.md section 8.
#pragma once

#include <cstdint>
#include <string_view>

#include "base/status.h"
#include "filter/filter.h"

namespace vw::filter {

// Valid UTF-8 without surrogates or overlong forms. The text module has the same rule, but this
// module may not use it (DESIGN.md section 2).
bool is_utf8(std::string_view text);

// Finite numbers, valid UTF-8 and the depth limit. `level` is the level that a list or object at
// this place has. Adds the number of values, with all items inside, to `count`.
Status check_value(const Value& value, uint32_t level, uint64_t& count);

}  // namespace vw::filter
