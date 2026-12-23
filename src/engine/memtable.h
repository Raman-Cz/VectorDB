// The new rows of one collection, in memory. The log is their safe copy.
// Promise: rows never move, so a vector scan needs no lock while the committer adds rows.
// Design: docs/DESIGN.md section 8.
//
// The committer keeps one Memtable for each collection that has changed since the last flush. All
// of them are sealed together.
#pragma once

#include <memory>

#include "base/checksum.h"
#include "engine/rows.h"

namespace vw {

class Memtable final : public RowSource {
 public:
  // The key must be random and secret: clients choose ids and words.
  explicit Memtable(const HashKey& key);
  ~Memtable() override;

  // --- Only the committer calls these four, and never two at once. ---
  // Names the metric and the dimension of a vector field, before the first row with that field: for
  // all fields when the memtable is new, and for a field that is added later. Calling it again with
  // the same values does nothing. Rows of a dropped field stay.
  void set_metric(uint32_t field, index::Metric metric, uint32_t dim);
  // Adds a row and returns its number. If an older version of the id is in this memtable, it must
  // have been marked before, with the same seq or a lower one. Readers with an older snapshot
  // still find that version. Each text of the row needs its words, and each vector its dimension.
  uint32_t add(PreparedRow row, uint64_t seq);
  // The row was deleted or replaced by the request `seq`. A second mark is our own mistake.
  void mark(uint32_t row, uint64_t seq);
  uint64_t deleted_seq(uint32_t row) const;

  // The share of this row in the memory, for the budget. After any number of add() calls,
  // memory_bytes() has grown by at most the sum of their shares. One single add() can take more than
  // its own share, when a table doubles its size. So keep all shares reserved until the memtable is
  // sealed. From then on memory_bytes() is the final number.
  static uint64_t memory_needed(const PreparedRow& row);

  // --- RowSource ---
  uint32_t row_count() const override;
  std::string_view id(uint32_t row) const override;
  ByteSpan metadata(uint32_t row) const override;
  std::span<const float> vector(uint32_t field, uint32_t row) const override;
  Result<std::optional<std::string>> text(uint32_t field, uint32_t row) const override;
  Result<std::unique_ptr<TextReader>> open_texts() const override;
  std::optional<uint64_t> text_size(uint32_t field, uint32_t row) const override;
  uint64_t written_seq(uint32_t row) const override;
  bool visible(uint32_t row, uint64_t seq) const override;
  Bitmap visible_rows(uint64_t seq, uint32_t rows) const override;
  Bitmap with_vector(uint32_t field, uint32_t rows) const override;
  std::optional<uint32_t> find(std::string_view id, uint64_t seq) const override;
  // Always a full scan, without a lock. A field without set_metric gives no hits.
  Result<VectorAnswer> search_vector(const VectorQuery& query, const Bitmap& allowed) const override;
  const filter::FieldIndex* field_index(uint32_t field) const override;  // always null
  const text::Source* text_source(uint32_t field) const override;
  std::shared_lock<std::shared_mutex> text_lock() const override;
  uint64_t memory_bytes() const override;
  uint64_t build_bytes(const store::Schema& schema) const override;  // it looks at each row

 private:
  struct Data;
  std::unique_ptr<Data> data_;
};

}  // namespace vw
