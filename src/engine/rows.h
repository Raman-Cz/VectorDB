// What every place that holds rows can do: a memtable and a sealed segment look the same to a
// search, to a flush and to a merge.
// Promise: a reader with a snapshot at seq S sees exactly the rows with row.seq <= S < deleted_seq,
// while the committer adds and marks rows.
// Design: docs/DESIGN.md section 8.
//
// Fields are named by number here. A number that a source does not know means "no value".
#pragma once

#include <algorithm>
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

// The one rule for ids (docs/API.md section 8): 1 to 512 bytes, valid UTF-8, no control characters
// (U+0000 to U+001F, U+007F to U+009F). Whoever puts a row into a memtable must use it too, because
// a segment with another id does not open. An error is kInvalidArgument.
Status check_id(std::string_view id);

// The store keeps metric and type as plain numbers. A schema from a file or from the log must pass
// check_kinds (else kDamaged). After that, the other two are always right.
Status check_kinds(const store::Schema& schema);
inline index::Metric metric_of(const store::VectorField& field) { return index::Metric{field.metric}; }
inline filter::FieldType type_of(const store::IndexedField& field) { return filter::FieldType{field.type}; }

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

// Reads the texts of one row source, one after the other. For one thread. For a segment it keeps the
// file open, so it must not live longer than one job.
class TextReader {
 public:
  virtual ~TextReader() = default;
  virtual Result<std::optional<std::string>> text(uint32_t field, uint32_t row) = 0;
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
  // kDamaged also if the text is not valid UTF-8. For a segment this opens and reads the file.
  virtual Result<std::optional<std::string>> text(uint32_t field, uint32_t row) const = 0;
  // Gives the same texts. It is faster for many rows in rising order. The source must outlive it.
  virtual Result<std::unique_ptr<TextReader>> open_texts() const = 0;
  // The bytes of the text. Empty: the row has none. This never reads a file.
  virtual std::optional<uint64_t> text_size(uint32_t field, uint32_t row) const = 0;
  bool has_text(uint32_t field, uint32_t row) const { return text_size(field, row).has_value(); }

  // The request that wrote the row. A segment knows this only for all its rows together: there it is
  // the newest request that wrote one of them, so it is never too low.
  virtual uint64_t written_seq(uint32_t row) const = 0;
  virtual bool visible(uint32_t row, uint64_t seq) const = 0;
  // `rows` bits, for the rows 0 .. rows - 1.
  virtual Bitmap visible_rows(uint64_t seq, uint32_t rows) const = 0;
  // Which of the rows 0 .. rows - 1 have a value in this vector field.
  virtual Bitmap with_vector(uint32_t field, uint32_t rows) const = 0;
  // The version of this id that is visible at `seq`, if it is in this source. Takes the text lock.
  virtual std::optional<uint32_t> find(std::string_view id, uint64_t seq) const = 0;

  // Only rows of `allowed` can be hits. It has one bit for each row up to a row count that was seen.
  // Rows without this vector never are hits.
  virtual Result<VectorAnswer> search_vector(const VectorQuery& query, const Bitmap& allowed) const = 0;

  // Null: no index for this field. Then the filter reads each row, with the same answer.
  virtual const filter::FieldIndex* field_index(uint32_t field) const = 0;

  // Null: no row here has a text in this field. For a memtable, hold text_lock() from before
  // text_source() until the last use of it: its row count rises between two locks. A thread must
  // not take the lock twice.
  virtual const text::Source* text_source(uint32_t field) const = 0;
  virtual std::shared_lock<std::shared_mutex> text_lock() const = 0;  // empty for a segment

  virtual uint64_t memory_bytes() const = 0;
  // The memory for a new segment with all rows of this source: the segment itself, and the work to
  // write and to open it. An estimate that is rather too high.
  virtual uint64_t build_bytes(const store::Schema& schema) const = 0;
};

// The parts of build_bytes() that both sources compute in the same way.
// For each row: its mark, and its number in the lists that the build works with.
inline constexpr uint64_t kBuildRowBytes = 24;
// The most that the indexes of `fields` fields can take, for rows with so much metadata in all.
inline uint64_t most_index_bytes(uint64_t rows, uint64_t fields, uint64_t metadata_bytes) {
  constexpr uint64_t kEntry = 56;         // a string of its own, the start of its rows, and one row
  constexpr uint64_t kSmallestValue = 5;  // in stored metadata, with its name
  if (fields == 0) return 0;
  return std::min(rows * fields, metadata_bytes / kSmallestValue) * kEntry + metadata_bytes;
}

// What the committer keeps up to date for each collection, for snapshots and stats.
struct Totals {
  uint64_t rows = 0;
  std::map<uint32_t, uint64_t> vectors;      // vector field -> visible rows with a value
  std::map<uint32_t, text::Totals> texts;    // text field -> visible rows with a text, and words
  // For one row that becomes visible, or stops being visible. Only fields of the schema count.
  // Both take the text lock of the source.
  void add(const store::Schema& schema, const RowSource& source, uint32_t row);
  void remove(const store::Schema& schema, const RowSource& source, uint32_t row);
  // For a field that was dropped from the schema.
  void forget(uint32_t field);
  // Counts again from the rows. Recovery and tests use it.
  static Totals count(const store::Schema& schema, const std::vector<const RowSource*>& sources, uint64_t seq);
  friend bool operator==(const Totals& a, const Totals& b);  // a missing field equals zero
};

}  // namespace vw
