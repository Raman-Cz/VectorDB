// Reads single values out of stored metadata without copying them.
// Promise: never reads outside the bytes. Only read_object checks that the bytes are a correct
// stored object; the functions here rely on that check.
// Layout: DESIGN.md section 6. An object is a row of entries (key, value) in key order. A value is
// one tag byte, then its content. Strings, lists and objects start with their length in bytes.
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

std::optional<StoredValue> find_field(ByteSpan object, std::string_view field);
bool equal(const StoredValue& a, const Value& b);
std::optional<int> compare(const StoredValue& a, const Value& b);

}  // namespace vw::filter
