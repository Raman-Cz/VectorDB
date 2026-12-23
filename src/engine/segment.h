// A sealed segment that is open: its rows, marks, indexes and graphs.
// Promise: open() accepts only a file that fits its manifest entry and its schema. After that, no
// call reads outside of the segment, whatever the file holds. Between two calls a segment keeps no
// file open. So a file must stay in the folder until in_use() has expired.
// Design: docs/DESIGN.md sections 6, 8 and 9.
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/checksum.h"
#include "base/thread_pool.h"
#include "engine/rows.h"
#include "fs/fs.h"
#include "store/manifest.h"
#include "store/segment.h"

namespace vw {

// Rows that go into a new segment, in this order. Each id may occur once over all picks. A caller
// takes the numbers from visible_rows(seq) of one seq, and the schema as it was at this seq.
struct Pick {
  const RowSource* source = nullptr;
  std::vector<uint32_t> rows;
};
// Makes the content of a segment file with codes, field indexes and keyword lists for the fields
// of the schema. Fields that the schema does not know are left out. A flush, a merge, a purge and
// salvage all use this one function. A flush picks from one memtable, a merge from segments.
// kDamaged: a picked row breaks the schema, for example a declared field with a value of another type.
Result<store::SegmentContent> build_content(const store::Schema& schema, const std::vector<Pick>& picks,
                                            const HashKey& key, ThreadPool& pool);

class Segment final : public RowSource {
  struct Token {};  // only open() and with_graph() can make a segment
  struct Rows;      // from the file; shared by all objects for this file
  struct Marks;     // shared too

 public:
  // Reads and checks everything except the text bodies and the graphs. Marks of the entry are
  // deleted for every snapshot. kDamaged: the file breaks a rule, or does not fit entry or schema.
  // Fields that the schema does not know are ignored: they were dropped. A field that the file does
  // not know was declared later: it has no index, and every answer is the same without it.
  // The schema must not be newer than the marks. A row that was deleted before a field was declared
  // can hold a value of another type, and only its mark says that this is not damage.
  static Result<std::shared_ptr<Segment>> open(Fs& fs, const std::string& folder, const store::Id16& database_id,
                                               const store::SegmentEntry& entry, const store::Schema& schema,
                                               const HashKey& key);
  Segment(Token, std::shared_ptr<const Rows> rows, std::shared_ptr<Marks> marks);
  ~Segment() override;

  uint64_t number() const;     // of the file
  uint64_t file_bytes() const;
  // The file still holds bytes of a field that the schema does not know any more.
  bool has_dropped_field(const store::Schema& schema) const;

  // --- Only the committer. ---
  void mark(uint32_t row, uint64_t seq);
  uint64_t deleted_seq(uint32_t row) const;
  uint32_t marked_count() const;
  std::vector<uint32_t> marked_rows() const;  // rising, for the manifest

  // --- Graphs. ---
  // Builds and serializes a graph for one field. Does not change the segment. write_graph_file()
  // stores the bytes. After a cancel: kResourceExhausted with the message "cancelled".
  Result<Bytes> build_graph(uint32_t field, ThreadPool& pool, const std::atomic<bool>* cancel) const;
  // Reads the graph file. The new object shares rows and marks with this one. A damaged or missing
  // file is an error here; the caller goes on without a graph and builds it again.
  Result<std::shared_ptr<Segment>> with_graph(Fs& fs, const std::string& folder, uint32_t field,
                                              uint64_t file_number) const;
  std::map<uint32_t, uint64_t> graph_files() const;  // vector field -> file number
  bool graph_trusted(uint32_t field) const;          // false also without a graph

  // Expires when no snapshot and no job uses the file any more. Only then may it be deleted.
  std::weak_ptr<const void> in_use() const;
  // Reads every byte again. Then builds the field indexes and the keyword lists from the rows and
  // compares them with the stored ones, and compares searches with and without codes. It needs
  // memory for one text field at a time.
  Status check_all(const store::Schema& schema) const;

  // --- RowSource ---
  uint32_t row_count() const override;
  std::string_view id(uint32_t row) const override;
  ByteSpan metadata(uint32_t row) const override;
  std::span<const float> vector(uint32_t field, uint32_t row) const override;
  Result<std::optional<std::string>> text(uint32_t field, uint32_t row) const override;
  Result<std::unique_ptr<TextReader>> open_texts() const override;
  bool has_text(uint32_t field, uint32_t row) const override;
  uint64_t written_seq(uint32_t row) const override;
  bool visible(uint32_t row, uint64_t seq) const override;
  Bitmap visible_rows(uint64_t seq, uint32_t rows) const override;
  Bitmap with_vector(uint32_t field, uint32_t rows) const override;
  std::optional<uint32_t> find(std::string_view id, uint64_t seq) const override;
  Result<VectorAnswer> search_vector(const VectorQuery& query, const Bitmap& allowed) const override;
  const filter::FieldIndex* field_index(uint32_t field) const override;
  const text::Source* text_source(uint32_t field) const override;
  std::shared_lock<std::shared_mutex> text_lock() const override;
  uint64_t memory_bytes() const override;

 private:
  static Result<std::shared_ptr<const Rows>> read_rows(Fs& fs, const std::string& folder, const store::Id16& database_id,
                                                       const store::SegmentEntry& entry, const store::Schema& schema,
                                                       const HashKey& key);
  Result<std::optional<std::string>> checked_text(uint32_t row, Result<std::optional<std::string>> text) const;
  std::shared_ptr<const Rows> rows_;
  std::shared_ptr<Marks> marks_;
  std::map<uint32_t, std::pair<uint64_t, std::shared_ptr<const index::Graph>>> graphs_;
};

// Creates the file <number>.graph with the bytes of Segment::build_graph, and syncs it. Returns its
// size. Like store::write_segment, it never deletes the file after an error.
Result<uint64_t> write_graph_file(Fs& fs, const std::string& folder, const store::Id16& database_id, uint64_t number,
                                  ByteSpan graph);

}  // namespace vw
