#include <algorithm>

#include "base/plant.h"
#include "store/segment.h"
#include "store/segment_format.h"

namespace vw::store {
namespace {

Status check_column(uint32_t field, const VectorColumn& column, uint64_t rows) {
  const std::string name = "vector field " + std::to_string(field);
  if (column.dim == 0) return invalid(name + " has dimension 0");
  if (column.rows.size() == rows && rows > 0) {
    return invalid(name + ": every row has a vector, so `rows` must be empty");
  }
  for (size_t i = 0; i < column.rows.size(); ++i) {
    if (column.rows[i] >= rows) return invalid(name + " names a row that does not exist");
    const bool rises = i == 0 || column.rows[i - 1] < column.rows[i];
    if (!rises && !VW_PLANT("store.falling_rows_accepted")) return invalid(name + ": its row numbers do not rise");
  }
  const uint64_t vectors = column.rows.empty() ? rows : column.rows.size();
  uint64_t numbers = 0;
  if (!mul_fits(vectors, column.dim, numbers) || numbers != column.data.size()) {
    return invalid(name + " has " + std::to_string(column.data.size()) + " numbers, expected " +
                   std::to_string(vectors) +
                   " vectors of " + std::to_string(column.dim));
  }
  return {};
}

Status check_content(const SegmentContent& content) {
  const uint64_t rows = content.ids.size();
  if (rows > format::kMaxRows) return invalid("a segment holds at most 4294967294 rows");
  if (content.metadata.size() != rows) {
    return invalid("there are " + std::to_string(rows) + " ids and " + std::to_string(content.metadata.size()) +
                   " metadata values");
  }
  for (const auto& [field, texts] : content.texts) {
    if (texts.size() != rows) {
      return invalid("text field " + std::to_string(field) + " does not have one entry for each row");
    }
  }
  for (const auto& [field, column] : content.vectors) VW_TRY(check_column(field, column, rows));
  for (const auto& [name, bytes] : content.extra) {
    if (name.empty() || name.size() > kMaxSectionName - format::kExtra.size()) {
      return invalid("a name of index bytes has 1 to 122 bytes");
    }
  }
  const uint64_t sections = 3 * content.texts.size() + 2 * content.vectors.size() + content.extra.size();
  if (format::kFixedSections + sections > kMaxSections) {
    return invalid("the segment has too many fields for one file");
  }
  return {};
}

// Copies numbers through a small buffer, because a file takes bytes only.
template <class T>
Status append_numbers(ContainerWriter& out, const std::vector<T>& numbers) {
  constexpr size_t kPiece = kChunkSize / sizeof(T);
  Bytes piece;
  for (size_t at = 0; at < numbers.size(); at += kPiece) {
    const size_t count = std::min(kPiece, numbers.size() - at);
    piece.resize(count * sizeof(T));
    std::memcpy(piece.data(), numbers.data() + at, piece.size());
    VW_TRY(out.append(piece));
  }
  return {};
}

// The position of each row's bytes in the section behind this one, and the end of the last one.
Status write_starts(ContainerWriter& out, const std::string& name, uint32_t rows,
                    const std::function<uint64_t(uint32_t)>& size_of) {
  VW_TRY(out.begin_section(name));
  std::vector<uint64_t> piece = {0};
  uint64_t end = 0;
  for (uint32_t row = 0; row < rows; ++row) {
    end += size_of(row);
    piece.push_back(end);
    if (piece.size() * sizeof(uint64_t) < kChunkSize) continue;
    VW_TRY(append_numbers(out, piece));
    piece.clear();
  }
  return append_numbers(out, piece);
}

Status write_rows_section(ContainerWriter& out, const ContentSource& content) {
  ByteWriter bytes;
  bytes.put(content.row_count());
  const std::vector<uint32_t> texts = content.text_fields();
  bytes.put(uint64_t{texts.size()});
  for (const uint32_t field : texts) bytes.put(field);
  const auto vectors = content.vector_fields();
  bytes.put(uint64_t{vectors.size()});
  for (const auto& [field, dim] : vectors) {
    bytes.put(field);
    bytes.put(dim);
  }
  return out.add_section(format::kRows, bytes.span());
}

Status write_ids_and_metadata(ContainerWriter& out, const ContentSource& content) {
  const uint32_t rows = content.row_count();
  VW_TRY(write_starts(out, format::kIdStarts, rows, [&](uint32_t row) { return content.id(row).size(); }));
  VW_TRY(out.begin_section(format::kIdBytes));
  for (uint32_t row = 0; row < rows; ++row) VW_TRY(out.append(as_bytes(content.id(row))));
  VW_TRY(write_starts(out, format::kMetadataStarts, rows, [&](uint32_t row) { return content.metadata(row).size(); }));
  VW_TRY(out.begin_section(format::kMetadataBytes));
  for (uint32_t row = 0; row < rows; ++row) VW_TRY(out.append(content.metadata(row)));
  return {};
}

Status write_text(ContainerWriter& out, uint32_t field, ContentSource& content) {
  const uint32_t rows = content.row_count();
  Bytes present((uint64_t{rows} + 7) / 8, 0);
  VW_TRY(write_starts(out, format::text_section(field, "starts"), rows, [&](uint32_t row) {
    const std::optional<uint64_t> size = content.text_size(field, row);
    if (size) present[row / 8] = static_cast<uint8_t>(present[row / 8] | (1U << (row % 8)));
    return size.value_or(0);
  }));
  VW_TRY(out.add_section(format::text_section(field, "present"), present));
  VW_TRY(out.begin_section(format::text_section(field, "bytes")));
  for (uint32_t row = 0; row < rows; ++row) {
    const std::optional<uint64_t> size = content.text_size(field, row);
    if (!size) continue;
    VW_ASSIGN(const std::string text, content.text(field, row));
    // The starts are written already. With another size they would cut the texts at wrong places.
    if (text.size() != *size && !VW_PLANT("store.text_size_not_compared")) {
      return damaged("a text of row " + std::to_string(row) + " has " + std::to_string(text.size()) +
                     " bytes, expected " + std::to_string(*size));
    }
    VW_TRY(out.append(as_bytes(text)));
  }
  return {};
}

Status write_vectors(ContainerWriter& out, uint32_t field, uint32_t dim, ContentSource& content) {
  VW_ASSIGN(const VectorColumn column, content.vectors(field));
  VW_TRY(check_column(field, column, content.row_count()));
  if (column.dim != dim) return invalid("vector field " + std::to_string(field) + " has two dimensions");
  VW_TRY(out.begin_section(format::vector_section(field, "rows")));
  VW_TRY(append_numbers(out, column.rows));
  VW_TRY(out.begin_section(format::vector_section(field, "data")));
  return append_numbers(out, column.data);
}

// Content that is in memory already.
class ContentInMemory final : public ContentSource {
 public:
  explicit ContentInMemory(const SegmentContent& content) : content_(content) {}
  uint32_t row_count() const override { return static_cast<uint32_t>(content_.ids.size()); }
  std::string_view id(uint32_t row) const override { return content_.ids[row]; }
  ByteSpan metadata(uint32_t row) const override { return content_.metadata[row]; }
  std::vector<uint32_t> text_fields() const override { return names_of(content_.texts); }
  std::optional<uint64_t> text_size(uint32_t field, uint32_t row) const override {
    const std::optional<std::string>& text = content_.texts.at(field)[row];
    return text ? std::optional<uint64_t>(text->size()) : std::nullopt;
  }
  Result<std::string> text(uint32_t field, uint32_t row) override { return *content_.texts.at(field)[row]; }
  std::vector<std::pair<uint32_t, uint32_t>> vector_fields() const override {
    std::vector<std::pair<uint32_t, uint32_t>> fields;
    for (const auto& [field, column] : content_.vectors) fields.emplace_back(field, column.dim);
    return fields;
  }
  Result<VectorColumn> vectors(uint32_t field) override { return content_.vectors.at(field); }
  std::vector<std::string> extra_names() const override { return names_of(content_.extra); }
  Status write_extra(const std::string& name, const Output& out) override { return out(content_.extra.at(name)); }

 private:
  template <class Map>
  static std::vector<typename Map::key_type> names_of(const Map& map) {
    std::vector<typename Map::key_type> names;
    for (const auto& [name, item] : map) names.push_back(name);
    return names;
  }
  const SegmentContent& content_;
};

}  // namespace

Result<uint64_t> write_segment(std::unique_ptr<File> file, const Id16& database_id, uint64_t number, const HashKey& key,
                               ContentSource& content) {
  if (content.row_count() > format::kMaxRows) return invalid("a segment holds at most 4294967294 rows");
  // The table is not stored. Building it finds repeated ids, and ids that no reader would accept.
  VW_TRY(format::build_id_table(content.row_count(), [&](uint32_t row) { return content.id(row); }, key).status());
  ContainerWriter out(std::move(file), {FileKind::kSegment, database_id, number});
  VW_TRY(write_rows_section(out, content));
  VW_TRY(write_ids_and_metadata(out, content));
  for (const uint32_t field : content.text_fields()) VW_TRY(write_text(out, field, content));
  for (const auto& [field, dim] : content.vector_fields()) VW_TRY(write_vectors(out, field, dim, content));
  for (const std::string& name : content.extra_names()) {
    VW_TRY(out.begin_section(format::kExtra + name));
    VW_TRY(content.write_extra(name, [&](ByteSpan bytes) { return out.append(bytes); }));
  }
  VW_TRY(out.finish());
  return out.size();
}

Result<uint64_t> write_segment(Fs& fs, const std::string& folder, const Id16& database_id, uint64_t number,
                               const HashKey& key, const SegmentContent& content) {
  if (number == 0) return invalid("0 is not a file number");
  VW_TRY(check_content(content));
  ContentInMemory source(content);
  // The form above checks this again. But here no file may exist after it.
  VW_TRY(format::build_id_table(source.row_count(), [&](uint32_t row) { return source.id(row); }, key).status());
  VW_ASSIGN(auto file, fs.create(join_path(folder, file_name(FileKind::kSegment, number))));
  return write_segment(std::move(file), database_id, number, key, source);
}

}  // namespace vw::store
