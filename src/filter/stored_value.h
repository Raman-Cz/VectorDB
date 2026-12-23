// Reads single values out of stored metadata without copying them.
// Promise: never reads outside the bytes. Only read_object checks that the bytes are a correct
// stored object; the functions here rely on that check.
// Design: docs/API.md section 6 (rules), docs/CODE_RULES.md rule 8 (bytes).
//
// Layout: an object is its entries (key, value) in key order. A key is its length in bytes (32 bits)
// and its text. A value is one tag byte, then its content. Null, true and false have no content.
// Numbers take 8 bytes. Strings, lists and objects start with their length in bytes (32 bits).
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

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
// The value of one entry of a stored object, or nothing. It starts at byte `at`, and it leaves `at` at
// the first entry whose key is not lower. So the next higher key can go on there.
std::optional<StoredValue> find_value(ByteSpan object, std::string_view key, uint32_t& at);

// Finds one field after the other in many objects. The entries of an object are sorted by name, so
// this is fast for fields in rising order of their names: it looks at each entry about once. With
// 256 fields, a search from the front for each field took four times as long. Any other order gives
// the same answers.
class FieldFinder {
 public:
  FieldFinder(uint32_t rows, std::function<ByteSpan(uint32_t)> object_of)
      : object_of_(std::move(object_of)), next_entry_(rows, 0) {}
  // From now on, value_of() is about this field.
  void look_for(const std::string& name);
  std::optional<StoredValue> value_of(uint32_t row) { return find_value(object_of_(row), name_, next_entry_[row]); }

 private:
  std::function<ByteSpan(uint32_t)> object_of_;
  std::string name_;
  std::vector<uint32_t> next_entry_;  // for each object: where the search goes on
};

// The same as a stored value. It points into `value`. The content of a list or an object is left out.
StoredValue view_of(const Value& value);
bool accepts(FieldType type, const StoredValue& value);  // as for a Value

// The same answers as total_order and compare for two values of type Value.
int total_order(const StoredValue& a, const Value& b);
std::optional<int> compare(const StoredValue& a, const Value& b);

}  // namespace vw::filter
