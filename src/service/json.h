// JSON text to values.
// Promise: hostile text cannot use many times its own size of memory, and every limit holds before
// the values behind it exist. Integers are exact. A duplicate key is an error on every level.
// Design: docs/API.md sections 1, 6 and 8. docs/CODE_RULES.md rule 8.
//
// nlohmann/json finds the tokens. We build the values, because its own ones would turn vectors into
// lists of doubles and would keep only the last of two equal keys.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "base/status.h"

namespace vw::service {

struct Json;
using JsonList = std::vector<Json>;
using JsonObject = std::map<std::string, Json>;
using Floats = std::vector<float>;  // a list at a place where only a vector can stand

struct Json {
  std::variant<std::nullptr_t, bool, int64_t, double, std::string, JsonList, JsonObject, Floats> data = nullptr;
};

inline constexpr size_t kMaxBody = size_t{64} << 20;
// The deepest legal text is a filter: 16 levels of 2 brackets each, and a value of 15 levels inside.
inline constexpr size_t kMaxJsonDepth = 64;
// 4 MiB of text, where each byte can take 6 characters ("\u0041").
inline constexpr size_t kMaxStringText = size_t{24} << 20;
inline constexpr size_t kMaxNumberText = 1024;
// What the values of one request may use. 64 MiB of short values like "0," would need 1 GiB.
// Every request with 100 short metadata values in each of its 10,000 rows still fits.
inline constexpr size_t kMaxParsedBytes = size_t{128} << 20;

// The whole text must be one JSON value. Broken JSON is kInvalidArgument, a limit is kTooLarge.
// If the fault lies inside of one row, `row` gets its position in the list "rows", from 0.
Result<Json> parse_json(std::string_view text, std::optional<uint64_t>& row);

// For messages: 'name', and only the start of a long one.
std::string in_quotes(std::string_view name);

}  // namespace vw::service
