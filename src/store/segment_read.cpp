#include <algorithm>
#include <functional>

#include "base/check.h"
#include "base/plant.h"
#include "store/segment.h"
#include "store/segment_format.h"

namespace vw::store {
namespace {

using FieldAndDim = std::pair<uint32_t, uint32_t>;

// Large enough that the two chunks at the ends, which are read twice, cost little.
constexpr uint64_t kPiece = 64 * kChunkSize;

// Reads a section that must hold exactly `count` numbers. Compares with the real section length
// before it takes memory.
template <class T>
Status read_numbers(const ContainerReader& file, const std::string& name, uint64_t count, std::vector<T>& out) {
  VW_ASSIGN(const uint64_t length, file.length(name));
  uint64_t expected = 0;
  if (!mul_fits(count, sizeof(T), expected) || length != expected) {
    return damaged("section " + name + " has " + std::to_string(length) + " bytes, expected " + std::to_string(count) +
                   " numbers");
  }
  out.resize(count);
  for (uint64_t at = 0; at < length; at += kPiece) {
    VW_ASSIGN(const Bytes piece, file.read_part(name, at, std::min(kPiece, length - at)));
    std::memcpy(out.data() + at / sizeof(T), piece.data(), piece.size());
  }
  return {};
}

ByteSpan part_of(const Bytes& bytes, const std::vector<uint64_t>& starts, uint32_t row) {
  return ByteSpan(bytes).subspan(starts[row], starts[row + 1] - starts[row]);
}

}  // namespace

Result<std::unique_ptr<SegmentReader>> SegmentReader::open(Fs& fs, const std::string& folder, const Id16& database_id,
                                                           uint64_t number, const HashKey& key) {
  const std::string name = file_name(FileKind::kSegment, number);
  VW_ASSIGN(auto file, fs.open_read(join_path(folder, name)));
  VW_ASSIGN(ContainerReader container, ContainerReader::open(std::move(file), {FileKind::kSegment, database_id, number}));
  auto reader = std::make_unique<SegmentReader>(SegmentReader(std::move(container), key));
  VW_TRY(reader->load().with_context(name));
  return reader;
}

Status SegmentReader::load() {
  VW_ASSIGN(const Bytes bytes, file_.read(format::kRows));
  ByteReader in(bytes);
  row_count_ = in.get<uint32_t>();
  std::vector<uint32_t> text_fields(in.get_count(sizeof(uint32_t)));
  for (uint32_t& field : text_fields) field = in.get<uint32_t>();
  std::vector<FieldAndDim> vector_fields(in.get_count(2 * sizeof(uint32_t)));
  for (auto& [field, dim] : vector_fields) {
    field = in.get<uint32_t>();
    dim = in.get<uint32_t>();
  }
  if (!in.at_end() || row_count_ > format::kMaxRows) return damaged("the list of rows and fields is broken");
  // Each field may come once. A field that comes a thousand times would take a thousand times its memory.
  const std::ranges::greater_equal not_rising;
  if (std::ranges::adjacent_find(text_fields, not_rising) != text_fields.end() ||
      std::ranges::adjacent_find(vector_fields, not_rising, &FieldAndDim::first) != vector_fields.end()) {
    return damaged("the field numbers do not rise");
  }
  VW_TRY(load_ids());
  VW_ASSIGN(metadata_bytes_, file_.read(format::kMetadataBytes));
  VW_TRY(load_starts(format::kMetadataStarts, metadata_bytes_.size(), metadata_starts_));
  for (const uint32_t field : text_fields) VW_TRY(load_text(field));
  for (const auto& [field, dim] : vector_fields) VW_TRY(load_vectors(field, dim));
  return {};
}

// `end` is the length of the section that the starts point into.
Status SegmentReader::load_starts(const std::string& name, uint64_t end, std::vector<uint64_t>& out) const {
  VW_TRY(read_numbers(file_, name, uint64_t{row_count_} + 1, out));
  if (VW_PLANT("store.starts_not_checked")) return {};
  if (out.front() != 0 || out.back() != end || !std::ranges::is_sorted(out)) {
    return damaged("section " + name + " points outside of its bytes");
  }
  return {};
}

Status SegmentReader::load_ids() {
  VW_ASSIGN(id_bytes_, file_.read(format::kIdBytes));
  VW_TRY(load_starts(format::kIdStarts, id_bytes_.size(), id_starts_));
  VW_TRY(read_numbers(file_, format::kIdTable, format::id_table_places(row_count_), id_table_));
  if (!VW_PLANT("store.id_table_row_not_checked") && std::ranges::max(id_table_) > row_count_) {
    return damaged("the id table names a row that does not exist");
  }
  // An id that the table does not find is a row that nobody can delete. This loop also finds two
  // rows with one id, and a wrong key.
  for (uint32_t row = 0; row < row_count_; ++row) {
    if (find(id(row)) != row && !VW_PLANT("store.id_table_not_searched")) {
      return damaged("the id table does not lead to row " + std::to_string(row) + " (or the key is wrong)");
    }
  }
  return {};
}

Status SegmentReader::load_text(uint32_t field) {
  VW_ASSIGN(const uint64_t end, file_.length(format::text_section(field, "bytes")));
  std::vector<uint64_t> starts;
  VW_TRY(load_starts(format::text_section(field, "starts"), end, starts));
  const std::string name = format::text_section(field, "present");
  VW_ASSIGN(const Bytes bits, file_.read(name));
  if (bits.size() != (uint64_t{row_count_} + 7) / 8) return damaged("section " + name + " has a wrong length");
  if (row_count_ % 8 != 0 && (bits.back() >> (row_count_ % 8)) != 0) {
    return damaged("section " + name + " names a row that does not exist");
  }
  Bitmap present(row_count_);
  for (uint32_t row = 0; row < row_count_; ++row) {
    if (((bits[row / 8] >> (row % 8)) & 1U) != 0) {
      present.set(row);
    } else if (starts[row] != starts[row + 1]) {
      return damaged("text field " + std::to_string(field) + " has bytes for a row without a text");
    }
  }
  text_starts_.emplace(field, std::move(starts));
  text_present_.emplace(field, std::move(present));
  return {};
}

Status SegmentReader::load_vectors(uint32_t field, uint32_t dim) {
  if (dim == 0) return damaged("vector field " + std::to_string(field) + " has dimension 0");
  VectorColumn column;
  column.dim = dim;
  const std::string name = format::vector_section(field, "rows");
  VW_ASSIGN(const uint64_t length, file_.length(name));
  VW_TRY(read_numbers(file_, name, length / sizeof(uint32_t), column.rows));
  const bool rises = std::ranges::adjacent_find(column.rows, std::ranges::greater_equal()) == column.rows.end();
  const bool inside = column.rows.empty() || column.rows.back() < row_count_;
  if ((!rises || !inside) && !VW_PLANT("store.vector_row_not_checked")) {
    return damaged("section " + name + " has row numbers that do not rise or do not exist");
  }
  if (column.rows.size() == row_count_ && row_count_ > 0) {
    return damaged("section " + name + " must be empty when every row has a vector");
  }
  const uint64_t numbers = (column.rows.empty() ? row_count_ : column.rows.size()) * uint64_t{dim};  // both below 2^32
  VW_TRY(read_numbers(file_, format::vector_section(field, "data"), numbers, column.data));
  vectors_.emplace(field, std::move(column));
  return {};
}

std::string_view SegmentReader::id(uint32_t row) const {
  VW_CHECK(row < row_count_);
  return as_text(part_of(id_bytes_, id_starts_, row));
}

ByteSpan SegmentReader::metadata(uint32_t row) const {
  VW_CHECK(row < row_count_);
  return part_of(metadata_bytes_, metadata_starts_, row);
}

std::optional<uint32_t> SegmentReader::find(std::string_view wanted) const {
  const uint64_t places = id_table_.size();
  // A hostile file can fill every place. The search then ends after one round.
  const uint64_t limit = VW_PLANT("store.id_search_without_end") ? UINT64_MAX : places;
  uint64_t place = format::first_place(wanted, key_, places);
  for (uint64_t step = 0; step < limit; ++step) {
    const uint32_t entry = id_table_[place];
    if (entry == 0) return std::nullopt;
    if (id(entry - 1) == wanted) return entry - 1;
    place = (place + 1) & (places - 1);
  }
  return std::nullopt;
}

Result<std::optional<std::string>> SegmentReader::text(uint32_t field, uint32_t row) const {
  if (row >= row_count_) return invalid("row " + std::to_string(row) + " does not exist in this segment");
  const auto present = text_present_.find(field);
  if (present == text_present_.end() || !present->second.test(row)) return std::optional<std::string>();
  const std::vector<uint64_t>& starts = text_starts_.at(field);
  const uint64_t length = starts[row + 1] - starts[row];
  VW_ASSIGN(const Bytes bytes, file_.read_part(format::text_section(field, "bytes"), starts[row], length));
  return std::optional<std::string>(as_text(bytes));
}

std::vector<uint32_t> SegmentReader::text_fields() const {
  std::vector<uint32_t> out;
  for (const auto& [field, starts] : text_starts_) out.push_back(field);
  return out;
}

const VectorColumn* SegmentReader::vectors(uint32_t field) const {
  const auto it = vectors_.find(field);
  return it == vectors_.end() ? nullptr : &it->second;
}

std::optional<uint32_t> SegmentReader::slot_of(const VectorColumn& column, uint32_t row) const {
  if (column.rows.empty()) return row < row_count_ ? std::optional<uint32_t>(row) : std::nullopt;
  const auto it = std::ranges::lower_bound(column.rows, row);
  if (it == column.rows.end() || *it != row) return std::nullopt;
  return static_cast<uint32_t>(it - column.rows.begin());
}

bool SegmentReader::has_extra(const std::string& name) const { return file_.has(format::kExtra + name); }

Result<Bytes> SegmentReader::extra(const std::string& name) const { return file_.read(format::kExtra + name); }

uint64_t SegmentReader::memory_bytes() const {
  const auto bytes = [](const auto& values) { return uint64_t{values.size() * sizeof(values[0])}; };
  uint64_t total = bytes(id_starts_) + bytes(id_bytes_) + bytes(id_table_);
  total += bytes(metadata_starts_) + bytes(metadata_bytes_);
  for (const auto& [field, starts] : text_starts_) total += bytes(starts);
  for (const auto& [field, present] : text_present_) total += bytes(present.words());
  for (const auto& [field, column] : vectors_) total += bytes(column.rows) + bytes(column.data);
  return total;
}

}  // namespace vw::store
