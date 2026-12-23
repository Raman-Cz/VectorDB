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

// Depth: the metadata object is level 1, and each list or object inside adds one level. A filter
// is level 1, and each child adds one level.
inline constexpr uint32_t kMaxDepth = 16;
inline constexpr uint64_t kMaxMetadataBytes = 1U << 20;  // of the stored form
inline constexpr uint32_t kMaxFilterParts = 1024;        // filters at every level, together
inline constexpr uint32_t kMaxFilterValues = 10'000;     // values of all parts; items of a list count too

// Finite floats, valid UTF-8 keys and strings, depth and size limits.
Status check_metadata(const Object& metadata);

// Stored form of a metadata object. One object has exactly one stored form: read_object refuses
// every other one. An empty object has no bytes. 1 and 1.0 are equal in a filter, but they are
// stored apart, because a user gets back what he stored.
// The object must have passed check_metadata.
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
// It is slow on purpose: an `in` compares with each of its values. For many rows use find_rows.
// Here and below, the filter must have passed check_filter. Another filter stops the process.
bool matches(const Filter& filter, const Object& metadata);
// The same answer straight from stored bytes, without building the whole object. It prepares the
// filter for this one row. For many rows use find_rows, also if no field has an index.
// `metadata` must have passed read_object once.
bool matches_stored(const Filter& filter, ByteSpan metadata);

enum class FieldType : uint8_t { kString = 1, kInt = 2, kFloat = 3, kBool = 4 };
const char* field_type_name(FieldType type);
// A declared field accepts its own type and null. kFloat also accepts an integer.
bool accepts(FieldType type, const Value& value);

class StopCheck;     // stop_check.h
struct StoredValue;  // stored_value.h

// Finds the rows of a sealed segment for one declared field.
//
// Limit: read() checks that the bytes are a possible index, not that they fit the metadata of the
// segment. Somebody who can write a file with correct checksums can store an index that gives other
// rows than matches(). The check command of the engine builds the index again and compares.
class FieldIndex {
 public:
  // value_of(row) is empty if the row lacks the field. Its bytes must stay valid during the call.
  // kDamaged: a value does not pass accepts().
  static Result<FieldIndex> build(FieldType type, uint32_t row_count,
                                  const std::function<std::optional<StoredValue>(uint32_t)>& value_of);
  static Result<FieldIndex> build(FieldType type, const std::vector<std::optional<Value>>& values);
  void write(ByteWriter& out) const;
  // `drain` is called often, and it may empty `out`. So a long form needs no second copy in memory.
  Status write(ByteWriter& out, const std::function<Status(ByteWriter&)>& drain) const;
  static Result<FieldIndex> read(ByteSpan bytes, FieldType type, uint32_t row_count);
  // For every op with a field. The answer equals matches() on each row. The field name of the
  // filter is not looked at.
  Bitmap find(const Filter& filter) const;
  // After a stop the rows are not complete and must not be used.
  Bitmap find(const Filter& filter, StopCheck& stop) const;
  uint64_t memory_bytes() const;
  FieldType type() const { return type_; }
  uint32_t row_count() const { return row_count_; }

 private:
  FieldType type_ = FieldType::kString;
  uint32_t row_count_ = 0;
  template <class Key>
  struct Table {
    std::vector<Key> keys;                // sorted, without copies
    std::vector<uint32_t> starts = {0};   // rows of key i are rows[starts[i] .. starts[i + 1])
    std::vector<uint32_t> rows;
  };
  template <class Key, class Entry>
  static void fill(Table<Key>& table, std::vector<Entry>& entries);
  template <class Key>
  Status read_table(ByteReader& in, Table<Key>& table);
  Status add_present(uint32_t row);
  template <class Key, class Wanted>
  static void add_rows(const Table<Key>& table, Op op, const Wanted& wanted, Bitmap& out);
  void add_matches(Op op, const Value& wanted, Bitmap& out) const;

  Table<std::string> strings_;  // kString
  Table<int64_t> ints_;         // kInt; kBool as 0 and 1; kFloat for integers that no float equals
  Table<double> floats_;        // kFloat
  Bitmap present_;              // the field exists and is not null
  Bitmap null_;                 // the field exists and is null
};

struct FoundRows {
  Bitmap rows;           // after a stop: only rows whose answer is known to be true
  bool stopped = false;  // some rows were not checked
};
// Rows of a segment that pass the filter. Declared fields use `indexes`; for the rest,
// `stored_metadata(row)` gives the stored object. Both ways may be mixed in one filter.
// kInvalidArgument: an index is null or was made for another number of rows.
//
// `should_stop` is asked at the start and then after less than 10 ms of work, also inside one large
// row (longest time measured: 6 ms). After the first true it is not asked again, and the search ends.
Result<FoundRows> find_rows(const Filter& filter, uint32_t row_count,
                            const std::map<std::string, const FieldIndex*>& indexes,
                            const std::function<ByteSpan(uint32_t)>& stored_metadata,
                            const std::function<bool()>& should_stop);

}  // namespace vw::filter
