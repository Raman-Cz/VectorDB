// The inside of a Segment: what came from its file, and its marks.
// Promise: Rows never changes after open. Marks change, and any thread may read them meanwhile.
// Design: docs/DESIGN.md sections 6 and 8.
#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <vector>

#include "base/plant.h"
#include "engine/segment.h"
#include "engine/segment_sections.h"

namespace vw {

struct SegmentVectors {
  const store::VectorColumn* column = nullptr;  // owned by the reader of the file
  index::VectorSet set;                         // slot i is the vector of row rows[i], or of row i
  index::CodeSet codes;
  Bitmap rows;                                  // the rows with a vector
};
struct SegmentWords {
  Bitmap present;  // the rows with a text
  text::SealedText words;
};

struct Segment::Rows {
  std::unique_ptr<store::SegmentReader> file;
  store::Id16 database_id{};
  uint64_t number = 0;
  HashKey key{};
  sections::FieldList fields;  // all fields of the schema when the file was made
  uint64_t newest_seq = 0;     // no row was written by a later request
  // Only fields that the schema still knows, by field number.
  std::map<uint32_t, SegmentVectors> vectors;
  std::map<uint32_t, SegmentWords> texts;
  std::map<uint32_t, filter::FieldIndex> indexes;
  uint64_t memory = 0;

  const SegmentVectors* vectors_of(uint32_t field) const {
    const auto entry = vectors.find(field);
    return entry == vectors.end() ? nullptr : &entry->second;
  }
};

struct Segment::Marks {
  explicit Marks(uint32_t rows) : deleted(rows), any((uint64_t{rows} + 63) / 64) {
    for (auto& seq : deleted) seq.store(kNeverDeleted, std::memory_order_relaxed);
  }
  void add(uint32_t row, uint64_t seq) {
    // First the seq, then the bit: who sees the bit also sees the seq.
    deleted[row].store(seq, std::memory_order_release);
    any[row / 64].fetch_or(uint64_t{1} << (row % 64), std::memory_order_release);
    count.fetch_add(1, std::memory_order_relaxed);
  }
  uint64_t memory_bytes() const { return (deleted.capacity() + any.capacity()) * sizeof(uint64_t); }

  std::vector<std::atomic<uint64_t>> deleted;
  // One bit for each row with a mark. Most rows have none, and this makes the common case fast.
  std::vector<std::atomic<uint64_t>> any;
  std::atomic<uint32_t> count{0};
  const bool shows_replaced = VW_PLANT("engine.sealed_mark_one_seq_late");  // read once, see memtable.cpp
};

}  // namespace vw
