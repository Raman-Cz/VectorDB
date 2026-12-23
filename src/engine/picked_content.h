// The content of every new segment, made from rows that exist already. A flush, a merge, a purge and
// salvage all use this one class (D29).
// Promise: beside the rows of the sources, it holds at most one vector field or one field index in
// memory, and one text. A segment of 1,000,000 rows needs that.
// Design: docs/DESIGN.md sections 6 and 8 ("Memory budget").
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/thread_pool.h"
#include "engine/segment.h"
#include "filter/stored_value.h"
#include "store/segment.h"

namespace vw {

class PickedContent final : public store::ContentSource {
 public:
  // The arguments must outlive the object.
  PickedContent(const store::Schema& schema, const std::vector<Pick>& picks, ThreadPool& pool)
      : schema_(schema), picks_(picks), pool_(pool) {}
  PickedContent(const store::Schema&, std::vector<Pick>&&, ThreadPool&) = delete;  // a temporary list would be gone
  PickedContent(const PickedContent&) = delete;
  PickedContent& operator=(const PickedContent&) = delete;
  // Call this first, once. It reads no file. kInvalidArgument: a pick is wrong. kDamaged: the schema
  // breaks a rule.
  Status prepare();

  // The first error that came from the rows, for example damage in a source. The writer returns the
  // same error, but it also returns errors of the new file, and the engine treats these differently.
  const Status& source_error() const { return source_error_; }

  // --- ContentSource ---
  uint32_t row_count() const override { return rows_; }
  std::string_view id(uint32_t row) const override;
  ByteSpan metadata(uint32_t row) const override;
  std::vector<uint32_t> text_fields() const override { return text_fields_; }
  std::optional<uint64_t> text_size(uint32_t field, uint32_t row) const override;
  Result<std::string> text(uint32_t field, uint32_t row) override;
  std::vector<std::pair<uint32_t, uint32_t>> vector_fields() const override;
  Result<store::VectorColumn> vectors(uint32_t field) override;
  std::vector<std::string> extra_names() const override;
  Status write_extra(const std::string& name, const Output& out) override;

 private:
  struct Place {
    const RowSource* source;
    uint32_t row;  // in the source
  };
  Status check_picks();
  void find_fields();
  void list_extra();
  Place place_of(uint32_t row) const;
  Status write_codes(const store::VectorField& field, const Output& out);
  Status write_words(uint32_t field, const Output& out);
  Status write_index(const store::IndexedField& field, const Output& out);
  Status note(Status error);  // keeps the first one, and returns it

  const store::Schema& schema_;
  const std::vector<Pick>& picks_;
  ThreadPool& pool_;
  uint32_t rows_ = 0;
  std::vector<uint32_t> first_rows_;  // the first new row of each pick
  uint64_t newest_seq_ = 0;
  // Only fields that a picked row has a value for.
  std::vector<uint32_t> text_fields_;  // rising
  std::map<uint32_t, store::VectorField> vector_fields_;
  struct Section {
    std::string name;
    std::function<Status(const Output&)> write;
  };
  std::vector<Section> extra_;  // in the order of the file
  filter::FieldFinder finder_{0, {}};
  std::unique_ptr<TextReader> reader_;  // of the source below
  const RowSource* reader_source_ = nullptr;
  Status source_error_;
};

// The memory that write_new_segment() needs for this many rows of the source, until the new segment
// is open. An estimate: it takes all rows as equally large.
uint64_t build_memory(const RowSource& source, uint64_t rows, const store::Schema& schema);

}  // namespace vw
