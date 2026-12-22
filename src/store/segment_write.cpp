#include <algorithm>

#include "base/plant.h"
#include "store/segment.h"
#include "store/segment_format.h"

namespace vw::store {
namespace {

Status check_column(uint32_t field, const VectorColumn& column, uint64_t rows) {
  const std::string name = "vector field " + std::to_string(field);
  if (column.dim == 0) return invalid(name + " has dimension 0");
  if (column.rows.size() == rows && rows > 0) return invalid(name + ": every row has a vector, so `rows` must be empty");
  for (size_t i = 0; i < column.rows.size(); ++i) {
    if (column.rows[i] >= rows) return invalid(name + " names a row that does not exist");
    const bool rises = i == 0 || column.rows[i - 1] < column.rows[i];
    if (!rises && !VW_PLANT("store.falling_rows_accepted")) return invalid(name + ": its row numbers do not rise");
  }
  const uint64_t vectors = column.rows.empty() ? rows : column.rows.size();
  uint64_t numbers = 0;
  if (!mul_fits(vectors, column.dim, numbers) || numbers != column.data.size()) {
    return invalid(name + " has " + std::to_string(column.data.size()) + " numbers, expected " + std::to_string(vectors) +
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

// Also finds repeated ids, because two equal ids meet in the table.
Result<std::vector<uint32_t>> build_id_table(const std::vector<std::string>& ids, const HashKey& key) {
  const uint64_t places = format::id_table_places(ids.size());
  std::vector<uint32_t> table(places, 0);
  for (uint32_t row = 0; row < ids.size(); ++row) {
    uint64_t place = format::first_place(ids[row], key, places);
    // At least half of the places stay empty, so this loop ends.
    for (; table[place] != 0; place = (place + 1) & (places - 1)) {
      const uint32_t other = table[place] - 1;
      if (ids[other] == ids[row] && !VW_PLANT("store.repeated_id_accepted")) {
        return invalid("the rows " + std::to_string(other) + " and " + std::to_string(row) + " have the same id");
      }
    }
    table[place] = row + 1;
  }
  return table;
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

ByteSpan bytes_in(const std::string& value) { return as_bytes(value); }
ByteSpan bytes_in(const Bytes& value) { return value; }
ByteSpan bytes_in(const std::optional<std::string>& value) { return value.has_value() ? as_bytes(*value) : ByteSpan(); }

template <class Item>
Status write_starts(ContainerWriter& out, const std::string& name, const std::vector<Item>& items) {
  std::vector<uint64_t> starts = {0};
  starts.reserve(items.size() + 1);
  for (const Item& item : items) starts.push_back(starts.back() + bytes_in(item).size());
  VW_TRY(out.begin_section(name));
  return append_numbers(out, starts);
}

template <class Item>
Status write_bytes(ContainerWriter& out, const std::string& name, const std::vector<Item>& items) {
  VW_TRY(out.begin_section(name));
  for (const Item& item : items) VW_TRY(out.append(bytes_in(item)));
  return {};
}

Bytes rows_section(const SegmentContent& content) {
  ByteWriter out;
  out.put(static_cast<uint32_t>(content.ids.size()));
  out.put(uint64_t{content.texts.size()});
  for (const auto& [field, texts] : content.texts) out.put(field);
  out.put(uint64_t{content.vectors.size()});
  for (const auto& [field, column] : content.vectors) {
    out.put(field);
    out.put(column.dim);
  }
  return out.take();
}

Status write_text(ContainerWriter& out, uint32_t field, const std::vector<std::optional<std::string>>& texts) {
  Bytes present((texts.size() + 7) / 8, 0);
  for (size_t row = 0; row < texts.size(); ++row) {
    if (texts[row].has_value()) present[row / 8] = static_cast<uint8_t>(present[row / 8] | (1U << (row % 8)));
  }
  VW_TRY(write_starts(out, format::text_section(field, "starts"), texts));
  VW_TRY(out.add_section(format::text_section(field, "present"), present));
  return write_bytes(out, format::text_section(field, "bytes"), texts);
}

}  // namespace

Result<uint64_t> write_segment(Fs& fs, const std::string& folder, const Id16& database_id, uint64_t number,
                               const HashKey& key, const SegmentContent& content) {
  if (number == 0) return invalid("0 is not a file number");
  VW_TRY(check_content(content));
  VW_ASSIGN(const std::vector<uint32_t> id_table, build_id_table(content.ids, key));

  VW_ASSIGN(auto file, fs.create(join_path(folder, file_name(FileKind::kSegment, number))));
  ContainerWriter out(std::move(file), {FileKind::kSegment, database_id, number});
  VW_TRY(out.add_section(format::kRows, rows_section(content)));
  VW_TRY(write_starts(out, format::kIdStarts, content.ids));
  VW_TRY(write_bytes(out, format::kIdBytes, content.ids));
  VW_TRY(out.begin_section(format::kIdTable));
  VW_TRY(append_numbers(out, id_table));
  VW_TRY(write_starts(out, format::kMetadataStarts, content.metadata));
  VW_TRY(write_bytes(out, format::kMetadataBytes, content.metadata));
  for (const auto& [field, texts] : content.texts) VW_TRY(write_text(out, field, texts));
  for (const auto& [field, column] : content.vectors) {
    VW_TRY(out.begin_section(format::vector_section(field, "rows")));
    VW_TRY(append_numbers(out, column.rows));
    VW_TRY(out.begin_section(format::vector_section(field, "data")));
    VW_TRY(append_numbers(out, column.data));
  }
  for (const auto& [name, bytes] : content.extra) VW_TRY(out.add_section(format::kExtra + name, bytes));
  VW_TRY(out.finish());
  return out.size();
}

}  // namespace vw::store
