// What every place that holds rows can do: a memtable and a sealed segment look the same to a
// search, to a flush and to a merge.
// Promise: a reader with a snapshot at seq S sees exactly the rows with row.seq <= S < deleted_seq,
// while the committer adds and marks rows.
// Design: docs/DESIGN.md section 8.
//
// Fields are named by number here. A number that a source does not know means "no value".
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/bitmap.h"
#include "base/bytes.h"
#include "base/status.h"
#include "engine/request.h"
#include "filter/filter.h"
#include "index/index.h"
#include "store/schema.h"
#include "text/text.h"

namespace vw {

// deleted_seq of a row that nobody deleted.
inline constexpr uint64_t kNeverDeleted = UINT64_MAX;

// A row that is ready for a memtable: checked against the schema, with its words counted. The
// caller's thread does this work, so that the committer does not have to.
struct PreparedRow {
  StoredRow stored;
  std::map<uint32_t, text::Counted> words;  // text field -> words of its text
};

struct VectorQuery {
  uint32_t field = 0;
  std::span<const float> vector;  // from index::prepare_vector
  uint32_t k = 10;
  uint32_t effort = 100;
  bool exact = false;             // never use a graph
  std::function<bool()> should_stop;
};
struct VectorHit {
  uint32_t row;
  float score;
};
struct VectorAnswer {
  std::vector<VectorHit> hits;  // best first, equal scores by id; at most k
  bool used_graph = false;      // the hits come from a graph
  bool stopped = false;
};

class RowSource {
 public:
  virtual ~RowSource() = default;

  // Rows 0 .. row_count() - 1 can be read. In a memtable the number rises, and rows beyond a
  // snapshot are not visible to it. Below, `row` must be under a row count that was seen.
  virtual uint32_t row_count() const = 0;
  virtual std::string_view id(uint32_t row) const = 0;
  virtual ByteSpan metadata(uint32_t row) const = 0;  // the stored form
  virtual std::span<const float> vector(uint32_t field, uint32_t row) const = 0;  // empty: no value
  virtual Result<std::optional<std::string>> text(uint32_t field, uint32_t row) const = 0;

  virtual bool visible(uint32_t row, uint64_t seq) const = 0;
  // `rows` bits, for the rows 0 .. rows - 1.
  virtual Bitmap visible_rows(uint64_t seq, uint32_t rows) const = 0;
  // The version of this id that is visible at `seq`, if it is in this source.
  virtual std::optional<uint32_t> find(std::string_view id, uint64_t seq) const = 0;

  // Only rows of `allowed` can be hits. Rows without this vector never are.
  virtual Result<VectorAnswer> search_vector(const VectorQuery& query, const Bitmap& allowed) const = 0;

  // Null: no index for this field. Then the filter reads each row, with the same answer.
  virtual const filter::FieldIndex* field_index(uint32_t field) const = 0;

  // Null: no row here has a text in this field. For a memtable, hold text_lock() from before
  // text_source() until the last use of it, and make the bitmaps under it too.
  virtual const text::Source* text_source(uint32_t field) const = 0;
  virtual std::shared_lock<std::shared_mutex> text_lock() const = 0;  // empty for a segment

  virtual uint64_t memory_bytes() const = 0;
};

// What the committer keeps up to date for each collection, for snapshots and stats.
struct Totals {
  uint64_t rows = 0;
  std::map<uint32_t, uint64_t> vectors;      // vector field -> visible rows with a value
  std::map<uint32_t, text::Totals> texts;    // text field -> visible rows with a text, and words
  // For one row that becomes visible, or stops being visible. Only fields of the schema count.
  void add(const store::Schema& schema, const RowSource& source, uint32_t row);
  void remove(const store::Schema& schema, const RowSource& source, uint32_t row);
  // Counts again from the rows. Recovery and tests use it.
  static Totals count(const store::Schema& schema, const std::vector<const RowSource*>& sources, uint64_t seq);
  friend bool operator==(const Totals& a, const Totals& b);  // a missing field equals zero
};

}  // namespace vw
