// Reads single values out of stored metadata without copying them.
// Promise: never reads outside the bytes. Only read_object checks that the bytes are a correct
// stored object; the functions here rely on that check.
// Design: docs/API.md section 6 (rules), docs/CODE_RULES.md rule 8 (bytes).
//
// Layout: an object is its entries (key, value) in key order. A key is its length in bytes (32 bits)
// and its text. A value is one tag byte, then its content. Null, true and false have no content.
// Numbers take 8 bytes. Strings, lists and objects start with their length in bytes (32 bits).
#pragma once

#include <optional>
#include <string_view>
#include <variant>

#include "base/bytes.h"
#include "filter/filter.h"

namespace vw::filter {

enum class Tag : uint8_t { kNull, kFalse, kTrue, kInt, kFloat, kString, kList, kObject };

struct StoredList {
  ByteSpan bytes;
};
struct StoredObject {
  ByteSpan bytes;
};
struct StoredValue {
  std::variant<std::nullptr_t, bool, int64_t, double, std::string_view, StoredList, StoredObject> data = nullptr;
};

// Null and a failed reader if there is no correct value here.
StoredValue read_value(ByteReader& in);
std::string_view read_key(ByteReader& in);

// The same answers as total_order and compare for two values of type Value.
int total_order(const StoredValue& a, const Value& b);
std::optional<int> compare(const StoredValue& a, const Value& b);

}  // namespace vw::filter
