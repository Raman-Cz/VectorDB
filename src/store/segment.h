// The rows of one sealed segment: ids, metadata, text, vectors, and named index bytes.
// Promise: what write_segment stored is what SegmentReader returns, or an error.
// Design: docs/DESIGN.md section 6. This module does not know what the index bytes mean.
// The sections of the file are the table in segment_format.h.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/bitmap.h"
#include "base/checksum.h"
#include "store/container.h"

namespace vw::store {

// Vectors of one field, without gaps: slot i belongs to row rows[i]. `rows` rises. If every row
// has a vector, `rows` is empty and slot equals row. A field without any vector has no column.
struct VectorColumn {
  uint32_t dim = 0;
  std::vector<uint32_t> rows;
  std::vector<float> data;
};

struct SegmentContent {
  std::vector<std::string> ids;        // one for each row, unique
  std::vector<Bytes> metadata;         // stored form, one for each row
  std::map<uint32_t, std::vector<std::optional<std::string>>> texts;  // text field id -> one for each row
  std::map<uint32_t, VectorColumn> vectors;                           // vector field id -> column
  std::map<std::string, Bytes> extra;  // named index bytes, for example "codes.3"; 1 to 122 bytes
};

// Creates the file, writes and syncs it. Returns its size. The key spreads the ids in the table
// that finds repeated ones. The table is not stored.
// Content that breaks a rule above is kInvalidArgument, and no file is created. After any other
// error the file may exist. It then does not open, or it is complete but not safe from a power cut.
// This function never deletes it: only the caller knows if deleting is still allowed (after a
// failed sync it is not).
Result<uint64_t> write_segment(Fs& fs, const std::string& folder, const Id16& database_id, uint64_t number,
                               const HashKey& key, const SegmentContent& content);

// Holds ids, metadata and vectors in memory. Text stays in the file and is read when needed.
class SegmentReader {
 public:
  // Reads and checks everything except the text bodies, and builds the id table with the key.
  static Result<std::unique_ptr<SegmentReader>> open(Fs& fs, const std::string& folder, const Id16& database_id,
                                                     uint64_t number, const HashKey& key);
  uint32_t row_count() const { return row_count_; }
  // For id() and metadata(), row must be below row_count(). Another row stops the process.
  std::string_view id(uint32_t row) const;
  std::optional<uint32_t> find(std::string_view id) const;
  ByteSpan metadata(uint32_t row) const;
  // Empty optional: the row has no text in this field, or the segment does not have the field.
  Result<std::optional<std::string>> text(uint32_t field, uint32_t row) const;
  std::vector<uint32_t> text_fields() const;
  // Null if the segment has no such field.
  const VectorColumn* vectors(uint32_t field) const;
  // Slot of a row in a column, or nothing if the row has no vector.
  std::optional<uint32_t> slot_of(const VectorColumn& column, uint32_t row) const;
  bool has_extra(const std::string& name) const;
  Result<Bytes> extra(const std::string& name) const;  // missing bytes are kDamaged
  uint64_t memory_bytes() const;
  uint64_t file_size() const { return file_.file_size(); }
  Status check_all() const { return file_.check_all(); }

 private:
  SegmentReader(ContainerReader file, const HashKey& key) : file_(std::move(file)), key_(key) {}
  Status load();
  Status load_starts(const std::string& name, uint64_t end, std::vector<uint64_t>& out) const;
  Status load_ids();
  Status load_text(uint32_t field);
  Status load_vectors(uint32_t field, uint32_t dim);
  ContainerReader file_;
  HashKey key_{};
  uint32_t row_count_ = 0;
  std::vector<uint64_t> id_starts_;
  Bytes id_bytes_;
  std::vector<uint32_t> id_table_;  // open addressing; row + 1, or 0 for an empty place
  std::vector<uint64_t> metadata_starts_;
  Bytes metadata_bytes_;
  std::map<uint32_t, std::vector<uint64_t>> text_starts_;
  std::map<uint32_t, Bitmap> text_present_;
  std::map<uint32_t, VectorColumn> vectors_;
};

}  // namespace vw::store
