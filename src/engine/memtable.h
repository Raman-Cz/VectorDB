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

  // --- Only the committer calls these three. ---
  // Adds a row and returns its number. If an older version of the id is in this memtable, it must
  // have been marked before, with the same seq or a lower one. Readers with an older snapshot
  // still find that version.
  uint32_t add(PreparedRow row, uint64_t seq);
  // The row was deleted or replaced by the request `seq`. A second mark is our own mistake.
  void mark(uint32_t row, uint64_t seq);
  uint64_t deleted_seq(uint32_t row) const;

  // An upper limit for what add() makes memory_bytes() grow, for the budget.
  static uint64_t memory_needed(const PreparedRow& row);

  // --- RowSource ---
  uint32_t row_count() const override;
  std::string_view id(uint32_t row) const override;
  ByteSpan metadata(uint32_t row) const override;
  std::span<const float> vector(uint32_t field, uint32_t row) const override;
  Result<std::optional<std::string>> text(uint32_t field, uint32_t row) const override;
  bool visible(uint32_t row, uint64_t seq) const override;
  Bitmap visible_rows(uint64_t seq, uint32_t rows) const override;
  std::optional<uint32_t> find(std::string_view id, uint64_t seq) const override;
  // Always a full scan. The metric comes with the query's field when the first vector is added, so
  // the committer names it here once for each vector field, before the first row with that field.
  void set_metric(uint32_t field, index::Metric metric, uint32_t dim);
  Result<VectorAnswer> search_vector(const VectorQuery& query, const Bitmap& allowed) const override;
  const filter::FieldIndex* field_index(uint32_t field) const override;  // always null
  const text::Source* text_source(uint32_t field) const override;
  std::shared_lock<std::shared_mutex> text_lock() const override;
  uint64_t memory_bytes() const override;

 private:
  struct Data;
  std::unique_ptr<Data> data_;
};

}  // namespace vw
