// Metadata values and filter rules.
// Promise: the field index and the row-by-row check always give the same answer.
// Rules: docs/API.md section 6. Limits: docs/API.md section 8.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "base/bitmap.h"
#include "base/bytes.h"
#include "base/status.h"

namespace vw::filter {

struct Value;
using List = std::vector<Value>;
using Object = std::map<std::string, Value>;  // sorted keys, so equal objects have equal bytes

struct Value {
  std::variant<std::nullptr_t, bool, int64_t, double, std::string, List, Object> data = nullptr;
};

// Exact: 1 equals 1.0, 2^53 + 1 does not equal 2^53 as a float, true does not equal 1.
bool equal(const Value& a, const Value& b);
// Order between two numbers or two strings (by bytes). Anything else has no order.
std::optional<int> compare(const Value& a, const Value& b);

inline constexpr uint32_t kMaxDepth = 16;
inline constexpr uint64_t kMaxMetadataBytes = 1U << 20;
inline constexpr uint32_t kMaxFilterParts = 1024;
inline constexpr uint32_t kMaxFilterValues = 10'000;

// Finite floats, valid UTF-8 keys and strings, depth and size limits.
Status check_metadata(const Object& metadata);

// Stored form of a metadata object. One object has exactly one stored form.
void write_object(ByteWriter& out, const Object& object);
Result<Object> read_object(ByteSpan bytes);

enum class Op : uint8_t { kEq, kNe, kIn, kLt, kLte, kGt, kGte, kExists, kContains, kAnd, kOr, kNot };

struct Filter {
  Op op = Op::kAnd;
  std::string field;               // not for kAnd, kOr, kNot
  std::vector<Value> values;       // one value; several for kIn; none for kExists
  std::vector<Filter> children;    // for kAnd, kOr; exactly one for kNot
};

// Shape and limits: an empty and, or, in is an error, and so are too many parts or values.
Status check_filter(const Filter& filter);
// Every field name in the filter, once each, sorted.
std::vector<std::string> fields_of(const Filter& filter);

// The plain check. It is the definition that every faster path is compared with.
bool matches(const Filter& filter, const Object& metadata);
// The same answer straight from stored bytes, without building the whole object.
// `metadata` must have passed read_object once.
bool matches_stored(const Filter& filter, ByteSpan metadata);

enum class FieldType : uint8_t { kString = 1, kInt = 2, kFloat = 3, kBool = 4 };
const char* field_type_name(FieldType type);
// A declared field accepts its own type and null. kFloat also accepts an integer.
bool accepts(FieldType type, const Value& value);

// Finds the rows of a sealed segment for one declared field.
class FieldIndex {
 public:
  // values[row] is empty if the row lacks the field.
  static FieldIndex build(FieldType type, const std::vector<std::optional<Value>>& values);
  void write(ByteWriter& out) const;
  static Result<FieldIndex> read(ByteSpan bytes, FieldType type, uint32_t row_count);
  // For every op with a field. The answer equals matches() on each row.
  Bitmap find(const Filter& filter) const;
  uint64_t memory_bytes() const;
  FieldType type() const { return type_; }

 private:
  FieldType type_ = FieldType::kString;
  uint32_t row_count_ = 0;
  // Sorted distinct keys, and for each key its rows. The author of filter.cpp adds the rest.
  std::vector<std::string> string_keys_;
  std::vector<int64_t> int_keys_;
  std::vector<double> float_keys_;
  std::vector<uint32_t> starts_;  // rows of key i are rows_[starts_[i] .. starts_[i + 1])
  std::vector<uint32_t> rows_;
  Bitmap present_;                // the field exists and is not null
  Bitmap null_;                   // the field exists and is null
};

// Rows of a segment that pass the filter. Declared fields use `indexes`; for the rest,
// `stored_metadata(row)` gives the stored object. Both ways may be mixed in one filter.
Bitmap find_rows(const Filter& filter, uint32_t row_count, const std::map<std::string, const FieldIndex*>& indexes,
                 const std::function<ByteSpan(uint32_t)>& stored_metadata);

}  // namespace vw::filter
