// From what a user sends, or what the log holds, to rows that can go into a memtable.
// Promise: a PreparedRow fits its schema completely: every field exists, every size is inside its
// limit, vectors are ready for their metric, and the words of each text are counted.
// Design: docs/DESIGN.md sections 3 and 4. Limits: docs/API.md section 8.
//
// Everything here only reads. The caller's thread does the heavy part, not the committer.
#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/status.h"
#include "engine/rows.h"
#include "engine/types.h"
#include "store/schema.h"

namespace vw {

inline constexpr uint64_t kMaxTextOfRow = uint64_t{4} << 20;  // all text fields of one row together

// For put. A name that is no field is kNotFound, a passed limit is kTooLarge, and every other fault
// is kInvalidArgument.
Result<PreparedRow> prepare_row(const store::Schema& schema, Row row);

// The parts that a set() names, by field number and ready for use.
struct PreparedChange {
  std::string id;
  std::map<uint32_t, std::optional<std::vector<float>>> vectors;  // empty: remove it
  std::map<uint32_t, std::optional<std::string>> texts;
  std::map<uint32_t, text::Counted> words;                        // of each text that is set
  std::map<std::string, std::optional<filter::Value>> metadata;
};
Result<PreparedChange> prepare_change(const store::Schema& schema, RowChange change);

// An existing row that is being changed. Fields that the schema does not know any more are left
// out. After load(), each apply() changes the named parts, and finish() gives the complete new row.
class ChangedRow {
 public:
  static Result<ChangedRow> load(const store::Schema& schema, const RowSource& source, uint32_t row);
  void apply(const PreparedChange& change);
  // The limits hold for the complete new row, so they are checked here again.
  Result<PreparedRow> finish(const store::Schema& schema) &&;

 private:
  std::string id_;
  std::map<uint32_t, std::vector<float>> vectors_;
  std::map<uint32_t, std::string> texts_;
  std::map<uint32_t, text::Counted> words_;
  filter::Object metadata_;
};

// For a row that was checked against an older version of the schema of the same collection.
// kNotFound: a field was dropped meanwhile. kInvalidArgument: a new field refuses a value.
Status check_row(const store::Schema& schema, const StoredRow& row);

// For a row from the log. Every fault is kDamaged.
Result<PreparedRow> prepare_stored(const store::Schema& schema, StoredRow row);

}  // namespace vw
