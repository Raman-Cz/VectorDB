#include "engine/segment.h"

#include <algorithm>

#include "base/check.h"
#include "base/plant.h"
#include "base/utf8.h"
#include "engine/segment_rows.h"

namespace vw {

Segment::Segment(Token, std::shared_ptr<const Rows> rows, std::shared_ptr<Marks> marks)
    : rows_(std::move(rows)), marks_(std::move(marks)) {}
Segment::~Segment() = default;

uint64_t Segment::number() const { return rows_->number; }
uint64_t Segment::file_bytes() const { return rows_->file->file_size(); }
std::weak_ptr<const void> Segment::in_use() const { return rows_; }

bool Segment::has_dropped_field(const store::Schema& schema) const {
  const auto is_gone = [](uint32_t field, const auto& fields) {
    return std::ranges::none_of(fields, [&](const auto& known) { return known.id == field; });
  };
  const sections::FieldList& written = rows_->fields;
  for (const uint32_t field : written.vectors) {
    // The list also names fields without any value here. They leave nothing in the file.
    if (is_gone(field, schema.vectors) && rows_->file->vectors(field) != nullptr) return true;
  }
  for (const uint32_t field : rows_->file->text_fields()) {
    if (is_gone(field, schema.texts)) return true;
  }
  return std::ranges::any_of(written.indexed, [&](uint32_t field) { return is_gone(field, schema.fields); });
}

void Segment::mark(uint32_t row, uint64_t seq) {
  VW_CHECK(row < row_count() && deleted_seq(row) == kNeverDeleted);
  marks_->add(row, seq);
}

uint64_t Segment::deleted_seq(uint32_t row) const {
  VW_CHECK(row < row_count());
  return marks_->deleted[row].load(std::memory_order_acquire);
}

uint32_t Segment::marked_count() const { return marks_->count.load(std::memory_order_relaxed); }

std::vector<uint32_t> Segment::marked_rows() const {
  std::vector<uint32_t> out;
  for (uint32_t word = 0; word < marks_->any.size(); ++word) {
    for (uint64_t bits = marks_->any[word].load(std::memory_order_acquire); bits != 0; bits &= bits - 1) {
      out.push_back(word * 64 + static_cast<uint32_t>(std::countr_zero(bits)));
    }
  }
  return out;
}

uint32_t Segment::row_count() const { return rows_->file->row_count(); }
std::string_view Segment::id(uint32_t row) const { return rows_->file->id(row); }
ByteSpan Segment::metadata(uint32_t row) const { return rows_->file->metadata(row); }

std::span<const float> Segment::vector(uint32_t field, uint32_t row) const {
  const SegmentVectors* vectors = rows_->vectors_of(field);
  if (vectors == nullptr) return {};
  const std::optional<uint32_t> slot = rows_->file->slot_of(*vectors->column, row);
  if (!slot) return {};
  return {vectors->set.at(*slot), vectors->set.dim};
}

Result<std::optional<std::string>> Segment::checked_text(uint32_t row, Result<std::optional<std::string>> text) const {
  if (!text.ok()) return text;
  const std::string name = "segment " + std::to_string(number()) + ": a text of row " + std::to_string(row);
  if (!text.value()) return damaged(name + " is missing");
  if (!valid_utf8(*text.value()) && !VW_PLANT("engine.segment_text_not_checked")) {
    return damaged(name + " is not valid UTF-8");
  }
  return text;
}

Result<std::optional<std::string>> Segment::text(uint32_t field, uint32_t row) const {
  if (!has_text(field, row)) return std::optional<std::string>();
  return checked_text(row, rows_->file->text(field, row));
}

Result<std::unique_ptr<TextReader>> Segment::open_texts() const {
  struct Reader final : TextReader {
    Reader(const Segment& the_segment, store::SegmentTexts the_texts)
        : segment(the_segment), texts(std::move(the_texts)) {}
    Result<std::optional<std::string>> text(uint32_t field, uint32_t row) override {
      if (!segment.has_text(field, row)) return std::optional<std::string>();
      return segment.checked_text(row, texts.text(field, row));
    }
    const Segment& segment;
    store::SegmentTexts texts;
  };
  VW_ASSIGN(store::SegmentTexts texts, rows_->file->open_texts());
  return std::unique_ptr<TextReader>(std::make_unique<Reader>(*this, std::move(texts)));
}

std::optional<uint64_t> Segment::text_size(uint32_t field, uint32_t row) const {
  if (!rows_->texts.contains(field)) return std::nullopt;  // also if the field was dropped
  return rows_->file->text_size(field, row);
}

uint64_t Segment::written_seq(uint32_t) const { return rows_->newest_seq; }

bool Segment::visible(uint32_t row, uint64_t seq) const { return seq < deleted_seq(row); }

Bitmap Segment::visible_rows(uint64_t seq, uint32_t rows) const {
  VW_CHECK(rows <= row_count());
  Bitmap out(rows, true);
  for (uint32_t word = 0; word < out.words().size(); ++word) {
    for (uint64_t bits = marks_->any[word].load(std::memory_order_acquire); bits != 0; bits &= bits - 1) {
      const uint32_t row = word * 64 + static_cast<uint32_t>(std::countr_zero(bits));
      if (row >= rows) break;
      const uint64_t gone = marks_->deleted[row].load(std::memory_order_relaxed);
      if (gone < seq || (gone == seq && !marks_->shows_replaced)) out.clear(row);
    }
  }
  return out;
}

Bitmap Segment::with_vector(uint32_t field, uint32_t rows) const {
  const SegmentVectors* vectors = rows_->vectors_of(field);
  if (vectors == nullptr) return Bitmap(rows);
  if (rows == row_count()) return vectors->rows;
  Bitmap out(rows);
  vectors->rows.for_each([&](uint32_t row) {
    if (row < rows) out.set(row);
  });
  return out;
}

std::optional<uint32_t> Segment::find(std::string_view id, uint64_t seq) const {
  const std::optional<uint32_t> row = rows_->file->find(id);
  return row && visible(*row, seq) ? row : std::nullopt;
}

const filter::FieldIndex* Segment::field_index(uint32_t field) const {
  const auto index = rows_->indexes.find(field);
  return index == rows_->indexes.end() ? nullptr : &index->second;
}

const text::Source* Segment::text_source(uint32_t field) const {
  const auto words = rows_->texts.find(field);
  return words == rows_->texts.end() ? nullptr : &words->second.words;
}

std::shared_lock<std::shared_mutex> Segment::text_lock() const { return {}; }

uint64_t Segment::memory_bytes() const {
  uint64_t total = rows_->memory + marks_->memory_bytes();
  // Each search that runs at the same time needs 2 more bytes for each node. This counts one.
  for (const auto& [field, graph] : graphs_) {
    total += graph.second->memory_bytes() + 2 * uint64_t{graph.second->nodes()};
  }
  return total;
}

uint64_t Segment::build_bytes(const store::Schema& schema) const {
  const auto has_no_index = [&](const store::IndexedField& field) { return !rows_->indexes.contains(field.id); };
  const auto new_fields = static_cast<uint64_t>(std::ranges::count_if(schema.fields, has_no_index));
  const uint64_t metadata_bytes = rows_->file->metadata_bytes();
  const uint64_t new_indexes = most_index_bytes(row_count(), new_fields, metadata_bytes);
  // While a segment opens, the stored form of one index is in memory too.
  const uint64_t largest = std::max(rows_->file->largest_extra(), new_indexes);
  return rows_->memory + row_count() * kBuildRowBytes + new_indexes + largest;
}

}  // namespace vw
