#include "store/segment_remains.h"

#include <algorithm>
#include <cstring>

#include "base/plant.h"
#include "store/segment_format.h"

namespace vw::store {

SectionWindow::SectionWindow(const ContainerReader& file, const std::string& name) : name_(name) {
  const auto start = file.position_of(name);
  const auto length = file.length(name);
  if (!start.ok() || !length.ok()) return;
  file_ = &file;
  start_ = start.value();
  length_ = length.value();
}

bool SectionWindow::read(uint64_t offset, std::span<uint8_t> out) {
  failed_ = offset;
  uint64_t end = 0;
  if (file_ == nullptr || !add_fits(offset, out.size(), end) || end > length_) return false;
  while (!out.empty()) {
    if (offset < range_.offset || offset >= range_.offset + range_.bytes) {
      const auto range = file_->chunk_around(name_, offset);
      if (!range.ok()) return false;
      range_ = range.value();
      auto bytes = file_->read_part(name_, range_.offset, range_.bytes);
      chunk_ = bytes.ok() ? std::move(bytes).value() : Bytes();
    }
    failed_ = offset;
    if (chunk_.empty()) return false;
    const uint64_t in_chunk = offset - range_.offset;
    const uint64_t count = std::min<uint64_t>(out.size(), range_.bytes - in_chunk);
    std::ranges::copy(ByteSpan(chunk_).subspan(in_chunk, count), out.begin());
    offset += count;
    out = out.subspan(count);
  }
  return true;
}

RowPart<Bytes> SegmentRemains::Items::read(uint32_t row) {
  const auto from = starts.number<uint64_t>(row);
  const auto to = from ? starts.number<uint64_t>(uint64_t{row} + 1) : std::nullopt;
  // Items never share bytes. Otherwise a hostile file could make each row as long as the file.
  if (!from || !to || *from < end || *to < *from || *to > bytes.length()) {
    return {std::nullopt, true, starts.failed_at()};
  }
  end = *to;
  Bytes out(*to - *from);
  if (!out.empty() && !bytes.read(*from, out) && !VW_PLANT("store.lost_part_given_out")) {
    return {std::nullopt, true, bytes.failed_at()};
  }
  return {std::move(out), false, 0};
}

RowPart<std::string> SegmentRemains::Texts::read(uint32_t row) {
  const RowPart<Bytes> text = items.read(row);
  const auto bits = present.number<uint8_t>(row / 8);
  if (!bits) return {std::nullopt, true, present.failed_at()};
  // The bit tells a row without a text from a row with an empty one.
  if (((*bits >> (row % 8)) & 1) == 0) return {};
  if (text.lost) return {std::nullopt, true, text.lost_at};
  return {std::string(as_text(*text.value)), false, 0};
}

// Moves to the first readable row number that is not below `row`. The numbers rise.
std::optional<uint32_t> SegmentRemains::Vectors::owner_from(uint32_t row) {
  for (; slot < rows.length() / sizeof(uint32_t); ++slot) {
    const auto owner = rows.number<uint32_t>(slot);
    if (!owner) {
      unknown = true;
      unknown_at = rows.failed_at();
      continue;
    }
    if (*owner >= row_count) usable = false;
    if (*owner >= row) return owner;
    if (last_owner && *owner <= *last_owner) usable = false;
    last_owner = owner;
    unknown = false;
  }
  return std::nullopt;
}

RowPart<std::vector<float>> SegmentRemains::Vectors::read(uint32_t row) {
  uint64_t of_row = row;
  if (usable && rows.length() > 0) {
    const auto owner = owner_from(row);
    if (usable && owner != row) {
      // A damaged number between two good ones can belong to any row between them.
      if (unknown && !VW_PLANT("store.unknown_slot_is_no_vector")) return {std::nullopt, true, unknown_at};
      return {};
    }
    of_row = slot;
  }
  if (!usable) return {std::nullopt, true, rows.failed_at()};
  Bytes bytes(uint64_t{dim} * sizeof(float));
  if (!data.read(of_row * bytes.size(), bytes)) return {std::nullopt, true, data.failed_at()};
  std::vector<float> values(dim);
  std::memcpy(values.data(), bytes.data(), bytes.size());
  return {std::move(values), false, 0};
}

namespace {

// A list of starts has one number more than there are rows.
std::optional<uint32_t> rows_of_list(const ContainerReader& file, const std::string& starts) {
  const auto length = file.length(starts);
  if (!length.ok() || length.value() < sizeof(uint64_t) || length.value() % sizeof(uint64_t) != 0) return std::nullopt;
  const uint64_t rows = length.value() / sizeof(uint64_t) - 1;
  if (rows > format::kMaxRows) return std::nullopt;
  return static_cast<uint32_t>(rows);
}

// The lengths of the two lists are in the footer, and a damaged footer can hold a wrong one. The
// number in the section `rows` has a checksum, so it decides which list is right. It never decides
// alone: the work must grow with the size of the file only.
std::optional<uint32_t> find_row_count(const ContainerReader& file, std::vector<std::string>& faults) {
  const auto by_ids = rows_of_list(file, format::kIdStarts);
  if (!by_ids.has_value() || VW_PLANT("store.row_counts_not_compared")) return by_ids;
  const auto by_metadata = rows_of_list(file, format::kMetadataStarts);
  const auto stored = SectionWindow(file, format::kRows).number<uint32_t>(0);
  if (by_metadata == by_ids && stored.value_or(*by_ids) == *by_ids) return by_ids;
  const uint32_t rows = stored.has_value() && stored == by_metadata ? *stored : stored == by_ids ? *by_ids
                        : std::max(*by_ids, by_metadata.value_or(0));
  const auto text = [](const std::optional<uint32_t>& count) { return count.has_value() ? std::to_string(*count) : "unknown"; };
  faults.push_back("the parts of the file do not agree on the number of rows. The list of ids: " + text(by_ids) + ". The list of metadata: " +
                   text(by_metadata) + ". The stored number: " + text(stored) + ". Used: " + std::to_string(rows));
  return rows;
}

}  // namespace

Result<std::unique_ptr<SegmentRemains>> SegmentRemains::open(Fs& fs, const std::string& folder, const Id16& database_id,
                                                             uint64_t number) {
  const std::string name = file_name(FileKind::kSegment, number);
  VW_ASSIGN(auto file, fs.open_read(join_path(folder, name)));
  std::vector<std::string> faults;
  const FileIdentity identity = {FileKind::kSegment, database_id, number};
  VW_ASSIGN(auto reader, ContainerReader::open_damaged(std::move(file), identity, faults));
  const auto rows = find_row_count(reader, faults);
  if (!rows.has_value()) return damaged(name + ": the number of rows is not known");
  return std::make_unique<SegmentRemains>(Token(), std::move(reader), std::move(faults), *rows);
}

Result<Bytes> SegmentRemains::extra(const std::string& name) const { return file_.read(format::kExtra + name); }

void SegmentRemains::start(const std::map<uint32_t, uint32_t>& dims, const std::vector<uint32_t>& text_fields) {
  const auto items = [&](const std::string& starts, const std::string& bytes) {
    return Items{SectionWindow(file_, starts), SectionWindow(file_, bytes), 0};
  };
  row_ = 0;
  ids_ = items(format::kIdStarts, format::kIdBytes);
  metadata_ = items(format::kMetadataStarts, format::kMetadataBytes);
  texts_.clear();
  vectors_.clear();
  for (const uint32_t field : text_fields) {
    Texts texts{items(format::text_section(field, "starts"), format::text_section(field, "bytes")),
                SectionWindow(file_, format::text_section(field, "present"))};
    // A name in the footer can be damaged. So a field exists if one of its sections does.
    const bool any_part = texts.items.starts.exists() || texts.items.bytes.exists() || texts.present.exists();
    if (any_part) texts_[field] = std::move(texts);
  }
  for (const auto& [field, dim] : dims) {
    Vectors vectors;
    vectors.rows = SectionWindow(file_, format::vector_section(field, "rows"));
    vectors.data = SectionWindow(file_, format::vector_section(field, "data"));
    vectors.dim = dim;
    vectors.row_count = row_count_;
    if (!vectors.rows.exists() && !vectors.data.exists()) continue;
    const uint64_t slots = vectors.rows.length() == 0 ? row_count_ : vectors.rows.length() / sizeof(uint32_t);
    vectors.usable = vectors.rows.exists() && vectors.data.exists() && vectors.rows.length() % sizeof(uint32_t) == 0 &&
                     vectors.data.length() == slots * dim * sizeof(float);
    vectors_[field] = std::move(vectors);
  }
}

RowRemains SegmentRemains::next() {
  RowRemains out;
  const RowPart<Bytes> id = ids_.read(row_);
  out.id = {std::nullopt, id.lost, id.lost_at};
  if (!id.lost) {
    out.id.value = std::string(as_text(*id.value));
    out.metadata = metadata_.read(row_);
    for (auto& [field, texts] : texts_) out.texts[field] = texts.read(row_);
    for (auto& [field, vectors] : vectors_) out.vectors[field] = vectors.read(row_);
  }
  ++row_;
  return out;
}

}  // namespace vw::store
