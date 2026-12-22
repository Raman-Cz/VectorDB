// Checks that metadata, filters and stored bytes share.
// Promise: recursion never goes deeper than kMaxDepth levels.
// Design: docs/API.md section 8.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "base/status.h"
#include "filter/filter.h"

namespace vw::filter {

// A name for an error message, in quotes. A long name is cut after a whole character near 64 bytes.
std::string quoted(std::string_view name);

// Finite numbers, valid UTF-8 and the depth limit. `level` is the level that a list or object at
// this place has. Adds the number of values, with all items inside, to `count`.
Status check_value(const Value& value, uint32_t level, uint64_t& count);

}  // namespace vw::filter
