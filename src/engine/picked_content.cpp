#include "engine/picked_content.h"

#include <algorithm>
#include <shared_mutex>

#include "base/check.h"
#include "base/plant.h"
#include "engine/segment_sections.h"

namespace vw {
namespace {

// Hands the bytes on as soon as they are a large piece. So a long section never is in memory as a whole.
Status hand_on(ByteWriter& bytes, const store::ContentSource::Output& out) {
  if (bytes.size() < store::kChunkSize || VW_PLANT("engine.sections_in_one_piece")) return {};
  VW_TRY(out(bytes.span()));
  bytes = ByteWriter();
  return {};
}

}  // namespace

// --- Preparation ---

Status PickedContent::prepare() {
  VW_TRY(check_kinds(schema_));
  VW_TRY(check_picks());
  find_fields();
  list_extra();
  if (!schema_.fields.empty()) finder_ = {rows_, [this](uint32_t row) { return metadata(row); }};
  return {};
}

Status PickedContent::check_picks() {
  uint64_t total = 0;
  for (const Pick& pick : picks_) {
    if (pick.source == nullptr) return invalid("a pick has no source");
    const uint32_t count = pick.source->row_count();
    const bool inside = std::ranges::all_of(pick.rows, [&](uint32_t row) { return row < count; });
    if (!inside) return invalid("a pick names a row that its source does not have");
    first_rows_.push_back(static_cast<uint32_t>(total));
    total += pick.rows.size();
    if (total >= UINT32_MAX) return invalid("too many rows for one segment");
    for (const uint32_t row : pick.rows) newest_seq_ = std::max(newest_seq_, pick.source->written_seq(row));
  }
  rows_ = static_cast<uint32_t>(total);
  return {};
}

void PickedContent::find_fields() {
  const auto any_row = [&](const auto& has_value) {
    return std::ranges::any_of(picks_, [&](const Pick& pick) {
      return std::ranges::any_of(pick.rows, [&](uint32_t row) { return has_value(*pick.source, row); });
    });
  };
  for (const store::VectorField& field : schema_.vectors) {
    const auto has_vector = [&](const RowSource& source, uint32_t row) {
      return !source.vector(field.id, row).empty();
    };
    if (any_row(has_vector)) vector_fields_.emplace(field.id, field);
  }
  for (const store::TextField& field : schema_.texts) {
    const auto has_text = [&](const RowSource& source, uint32_t row) { return source.has_text(field.id, row); };
    if (any_row(has_text)) text_fields_.push_back(field.id);
  }
  std::ranges::sort(text_fields_);
}

void PickedContent::list_extra() {
  const auto add = [&](const std::string& name, std::function<Status(const Output&)> write) {
    extra_.push_back({name, std::move(write)});
  };
  for (const auto& [id, field] : vector_fields_) {
    add(sections::codes(id), [this, &field](const Output& out) { return write_codes(field, out); });
  }
  for (const uint32_t field : text_fields_) {
    add(sections::words(field), [this, field](const Output& out) { return write_words(field, out); });
  }
  for (const store::IndexedField* field : sections::fields_by_name(schema_)) {
    add(sections::index(field->id), [this, field](const Output& out) { return write_index(*field, out); });
  }
  add(sections::kFields, [this](const Output& out) {
    ByteWriter bytes;
    sections::FieldList::of(schema_).write(bytes);
    return out(bytes.span());
  });
  add(sections::kOrigin, [this](const Output& out) {
    ByteWriter bytes;
    sections::Origin{schema_, VW_PLANT("engine.newest_seq_not_stored") ? 0 : newest_seq_}.write(bytes);
    return out(bytes.span());
  });
}

// --- Rows ---

PickedContent::Place PickedContent::place_of(uint32_t row) const {
  const auto next = std::ranges::upper_bound(first_rows_, row);
  const auto pick = static_cast<size_t>(next - first_rows_.begin()) - 1;
  return {picks_[pick].source, picks_[pick].rows[row - first_rows_[pick]]};
}

Status PickedContent::note(Status error) {
  if (source_error_.ok()) source_error_ = error;
  return error;
}

std::string_view PickedContent::id(uint32_t row) const {
  const Place place = place_of(row);
  return place.source->id(place.row);
}

ByteSpan PickedContent::metadata(uint32_t row) const {
  const Place place = place_of(row);
  return place.source->metadata(place.row);
}

std::optional<uint64_t> PickedContent::text_size(uint32_t field, uint32_t row) const {
  const Place place = place_of(row);
  return place.source->text_size(field, place.row);
}

Result<std::string> PickedContent::text(uint32_t field, uint32_t row) {
  const Place place = place_of(row);
  if (reader_source_ != place.source) {
    auto reader = place.source->open_texts();
    if (!reader.ok()) return note(reader.status());
    reader_ = std::move(reader).value();
    reader_source_ = place.source;
  }
  auto text = reader_->text(field, place.row);
  if (!text.ok()) return note(text.status());
  if (!text.value()) return note(damaged("a text of row " + std::to_string(place.row) + " is missing"));
  return *std::move(text).value();
}

std::vector<std::pair<uint32_t, uint32_t>> PickedContent::vector_fields() const {
  std::vector<std::pair<uint32_t, uint32_t>> fields;
  for (const auto& [id, field] : vector_fields_) fields.emplace_back(id, field.dim);
  return fields;
}

Result<store::VectorColumn> PickedContent::vectors(uint32_t field) {
  store::VectorColumn column;
  column.dim = vector_fields_.at(field).dim;
  for (uint32_t row = 0; row < rows_; ++row) {
    const Place place = place_of(row);
    const std::span<const float> vector = place.source->vector(field, place.row);
    if (vector.empty()) continue;
    if (vector.size() != column.dim) return note(invalid("a row has another dimension than the vector field"));
    column.rows.push_back(row);
  }
  column.data.reserve(column.rows.size() * column.dim);  // a list that grows takes up to twice the memory
  for (const uint32_t row : column.rows) {
    const Place place = place_of(row);
    const std::span<const float> vector = place.source->vector(field, place.row);
    column.data.insert(column.data.end(), vector.begin(), vector.end());
  }
  if (column.rows.size() == rows_) column.rows.clear();  // the store's sign for "every row has one"
  return column;
}

std::vector<std::string> PickedContent::extra_names() const {
  std::vector<std::string> names;
  for (const Section& section : extra_) names.push_back(section.name);
  return names;
}

Status PickedContent::write_extra(const std::string& name, const Output& out) {
  const auto section = std::ranges::find(extra_, name, &Section::name);
  VW_CHECK(section != extra_.end());
  return section->write(out);
}

// --- Sections of the engine ---

Status PickedContent::write_codes(const store::VectorField& field, const Output& out) {
  ByteWriter bytes;
  {
    VW_ASSIGN(const store::VectorColumn column, vectors(field.id));
    const auto count = static_cast<uint32_t>(column.data.size() / column.dim);
    index::CodeSet::build({column.data.data(), count, column.dim, metric_of(field)}, pool_).write(bytes);
  }
  return out(bytes.span());
}

// First one bit for each row, and then the index. It comes from the indexes of the sources: they know
// already which words each row has. The check command compares it with the texts.
Status PickedContent::write_words(uint32_t field, const Output& out) {
  ByteWriter bytes;
  Bitmap present(rows_);
  for (uint32_t row = 0; row < rows_; ++row) {
    if (text_size(field, row)) present.set(row);
  }
  sections::write_bits(bytes, present);
  std::map<const RowSource*, std::shared_lock<std::shared_mutex>> locks;  // nobody may lock a source twice
  std::vector<text::PickedRows> parts;
  for (const Pick& pick : picks_) {
    if (!locks.contains(pick.source)) locks.emplace(pick.source, pick.source->text_lock());
    parts.push_back({pick.source->text_source(field), pick.rows});
  }
  VW_TRY(text::write_joined(parts, bytes, [&](ByteWriter& piece) { return hand_on(piece, out); }));
  return out(bytes.span());
}

Status PickedContent::write_index(const store::IndexedField& field, const Output& out) {
  finder_.look_for(field.name);
  const auto index = filter::FieldIndex::build(type_of(field), rows_, [&](uint32_t row) { return finder_.value_of(row); });
  if (!index.ok()) return note(index.status().with_context(field.name));
  ByteWriter bytes;
  VW_TRY(index->write(bytes, [&](ByteWriter& piece) { return hand_on(piece, out); }));
  return out(bytes.span());
}

uint64_t build_memory(const RowSource& source, uint64_t rows, const store::Schema& schema) {
  const uint64_t all = std::max<uint64_t>(source.row_count(), 1);
  return (source.build_bytes(schema) + all - 1) / all * rows;
}

}  // namespace vw
