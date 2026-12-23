// The rows of one sealed segment: ids, metadata, text, vectors, and named index bytes.
// Promise: what write_segment stored is what SegmentReader returns, or an error.
// Design: docs/DESIGN.md section 6. This module does not know what the index bytes mean.
// The sections of the file are the table in segment_format.h.
//
// A segment that opens agrees with itself, and nothing more. The caller (the engine) must check:
// - each text field and vector field belongs to the schema of the collection, or was dropped from it;
// - the dimension of each column is the one in the schema;
// - each number in a vector is finite. This module stores and returns NaN and infinity as they are;
// - each metadata value is valid in its stored form;
// - row_count() is the row count in the manifest. The marks were checked only against that one, so a
//   mark can otherwise name a row that this file does not have.
#pragma once

#include <cstdint>
#include <functional>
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

// The same content, one part at a time. The writer asks for the parts in the order of these
// functions, and for the rows of a part in rising order. So a source can read or compute a part when
// it is needed, and a large segment never has to be in memory as a whole.
class ContentSource {
 public:
  using Output = std::function<Status(ByteSpan)>;
  virtual ~ContentSource() = default;
  virtual uint32_t row_count() const = 0;
  virtual std::string_view id(uint32_t row) const = 0;    // any row at any time; valid as long as the source
  virtual ByteSpan metadata(uint32_t row) const = 0;
  virtual std::vector<uint32_t> text_fields() const = 0;  // rising
  // Nothing: the row has no text. This is asked for all rows before the first text.
  virtual std::optional<uint64_t> text_size(uint32_t field, uint32_t row) const = 0;
  virtual Result<std::string> text(uint32_t field, uint32_t row) = 0;  // only for a row with a text
  virtual std::vector<std::pair<uint32_t, uint32_t>> vector_fields() const = 0;  // field and dimension, rising
  virtual Result<VectorColumn> vectors(uint32_t field) = 0;
  virtual std::vector<std::string> extra_names() const = 0;
  virtual Status write_extra(const std::string& name, const Output& out) = 0;
};

// Writes the content into a new empty file and syncs it. Returns its size. The errors are those of the
// form below, and also those of the source.
Result<uint64_t> write_segment(std::unique_ptr<File> file, const Id16& database_id, uint64_t number, const HashKey& key,
                               ContentSource& content);

// Creates the file, writes and syncs it. Returns its size. The key spreads the ids in the table
// that finds repeated ones. The table is not stored.
// Content that breaks a rule above is kInvalidArgument, and no file is created. Content that needs
// more than kMaxFileSize is kTooLarge. After that and after any other error the file may exist, and
// it is not safe. It can open after a power cut and have a torn body: check_all() and each read of
// a torn part are then kDamaged, and no wrong byte is returned.
// This function never deletes the file: only the caller knows if deleting is still allowed (after a
// failed sync it is not).
Result<uint64_t> write_segment(Fs& fs, const std::string& folder, const Id16& database_id, uint64_t number,
                               const HashKey& key, const SegmentContent& content);

class SegmentTexts;

// Holds ids, metadata and vectors in memory. Text stays in the file and is read when needed.
//
// After close_file() it holds no open file, because a process may have only 256 of them and a database
// can have thousands of segments. Then each call that reads the file opens it for itself. So the file
// must keep its name as long as somebody can read it: the engine deletes it only after that.
class SegmentReader {
 public:
  // Reads and checks everything except the text bodies and the index bytes, and builds the id table
  // with the key. text(), extra() and check_all() check those bytes later.
  // `expected_bytes` is the size that the manifest gives. Another size is kDamaged before anything
  // is read. It is empty only for salvage, which has no manifest. The memory of an open segment is
  // then limited by kMaxFileSize alone.
  static Result<std::unique_ptr<SegmentReader>> open(Fs& fs, const std::string& folder, const Id16& database_id,
                                                     uint64_t number, const HashKey& key,
                                                     std::optional<uint64_t> expected_bytes);
  void close_file() { file_.close_file(); }  // before other threads use the object
  uint32_t row_count() const { return row_count_; }
  // For id() and metadata(), row must be below row_count(). Another row stops the process.
  std::string_view id(uint32_t row) const;
  std::optional<uint32_t> find(std::string_view id) const;
  ByteSpan metadata(uint32_t row) const;
  // Empty optional: the row has no text in this field, or the segment does not have the field.
  // kDamaged also if the file is not there any more.
  Result<std::optional<std::string>> text(uint32_t field, uint32_t row) const;
  std::optional<uint64_t> text_size(uint32_t field, uint32_t row) const;  // reads no file
  // For many texts. It opens the file once. This object must outlive the answer.
  Result<SegmentTexts> open_texts() const;
  std::vector<uint32_t> text_fields() const;
  // Null if the segment has no such field.
  const VectorColumn* vectors(uint32_t field) const;
  // Slot of a row in a column, or nothing if the row has no vector.
  std::optional<uint32_t> slot_of(const VectorColumn& column, uint32_t row) const;
  bool has_extra(const std::string& name) const;
  Result<Bytes> extra(const std::string& name) const;  // missing bytes are kDamaged
  uint64_t memory_bytes() const;
  uint64_t file_size() const { return file_.file_size(); }
  uint64_t metadata_bytes() const { return metadata_bytes_.size(); }  // of all rows
  // The size of the longest index bytes. 0 without any.
  uint64_t largest_extra() const;
  Status check_all() const;

 private:
  friend class SegmentTexts;
  // The part of the section with the texts of this field that belongs to the row, if it has a text.
  struct TextPlace {
    uint64_t offset = 0;
    uint64_t length = 0;
  };
  SegmentReader(Fs& fs, std::string path, ContainerReader file, const HashKey& key)
      : fs_(&fs), path_(std::move(path)), file_(std::move(file)), key_(key) {}
  Result<ContainerReader> open_file() const;
  Result<std::optional<TextPlace>> place_of_text(uint32_t field, uint32_t row) const;
  Status load();
  Status load_starts(const std::string& name, uint64_t end, std::vector<uint64_t>& out) const;
  Status load_ids();
  Status load_text(uint32_t field);
  Status load_vectors(uint32_t field, uint32_t dim);
  Fs* fs_;
  std::string path_;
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

// Reads many texts of one segment through one open file. It keeps the last part that it has read. So
// the texts of one field in the order of their rows cost one read for each 64 KiB. For one thread.
class SegmentTexts {
 public:
  Result<std::optional<std::string>> text(uint32_t field, uint32_t row);

 private:
  friend class SegmentReader;
  SegmentTexts(const SegmentReader& segment, ContainerReader file) : segment_(&segment), file_(std::move(file)) {}
  const SegmentReader* segment_;
  ContainerReader file_;
  uint32_t field_ = 0;    // `part_` belongs to it
  uint64_t part_at_ = 0;  // position in the section with the texts
  Bytes part_;
};

}  // namespace vw::store
