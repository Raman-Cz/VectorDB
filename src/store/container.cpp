// Container file, format version 1. Integers are little-endian. A position counts bytes from the
// start of the file. B is the length of the body, F the length of the footer.
//
// | Part   | Position     | Bytes | Checksum                                                    |
// |--------|--------------|-------|-------------------------------------------------------------|
// | Header | 0            | 4096  | CRC32C in its last 4 bytes                                  |
// | Body   | 4096         | B     | one CRC32C for each 64 KiB of the body, kept in the footer  |
// | Footer | 4096 + B     | F     | CRC32C in the tail                                          |
// | Tail   | 4096 + B + F | 28    | none: each field has exactly one valid value for the file   |
//
// The whole file has at most 16 GiB, and MANIFEST at most 64 MiB.
//
// Header. Magic, format version, reader flags and checksum stay at these positions in every later version.
//
// | Position | Bytes | Field          | Rule                                                       |
// |----------|-------|----------------|------------------------------------------------------------|
// | 0        | 8     | magic          | the letters "vecwellF"                                     |
// | 8        | 4     | format version | 1                                                          |
// | 12       | 4     | reader flags   | 0. A reader refuses each bit that it does not know         |
// | 16       | 4     | writer flags   | 0. A reader ignores them                                   |
// | 20       | 4     | kind           | 1 manifest, 2 segment, 3 graph                             |
// | 24       | 16    | database id    | equal to the id in the manifest                            |
// | 40       | 8     | file number    | equal to the number in the file name. 0 for the manifest   |
// | 48       | 4     | key id         | 0, not encrypted                                           |
// | 52       | 4040  | zeros          | a reader ignores them. The checksum covers them            |
// | 4092     | 4     | checksum       | CRC32C of the bytes 0 to 4091                              |
//
// Body. The sections follow each other in the order of the footer. The first one starts at 4096.
// Each next one starts at the first multiple of 64 at or after the end of the one before. Zeros
// fill the gaps, also behind the last section, so B is a multiple of 64. Chunk i of the body
// holds the positions 4096 + i * 65536 up to 65536 bytes later. The last chunk can be shorter.
// The gaps belong to the chunks, so the chunk checksums cover them.
//
// Footer
//
// | Bytes | Field           | Rule                                                               |
// |-------|-----------------|--------------------------------------------------------------------|
// | 4     | section count   | at most 4096                                                       |
// |       | each section:   |                                                                    |
// | 4     | name length     | 1 to 128                                                           |
// | n     | name            | any bytes, unique in the file                                      |
// | 8     | position        | exactly the position that the rule for the body gives              |
// | 8     | length          | the section ends at or before the end of the body                  |
// |       | each chunk:     | as many as B needs. The footer ends after the last one             |
// | 4     | checksum        | CRC32C of the chunk                                                |
//
// Tail
//
// | Bytes | Field           | Rule                                                               |
// |-------|-----------------|--------------------------------------------------------------------|
// | 8     | footer position | 4096 + B, a multiple of 64                                         |
// | 8     | footer length   | F. Position + length + 28 is exactly the size of the file          |
// | 4     | footer checksum | CRC32C of the footer                                               |
// | 8     | magic           | the letters "vecwellE"                                             |
#include "store/container.h"

#include <algorithm>
#include <charconv>
#include <string_view>

#include "base/check.h"
#include "base/checksum.h"
#include "base/plant.h"
#include "store/container_format.h"

namespace vw::store {
namespace {

constexpr std::string_view kHeaderMagic = "vecwellF";
constexpr uint64_t kChecksumAt = kHeaderSize - 4;
constexpr uint64_t kUsedHeader = 52;
constexpr uint64_t kSectionEntry = 4 + 8 + 8;  // and the name

// The next multiple of 64. Callers pass positions inside a file, far below the overflow.
uint64_t aligned(uint64_t at) { return (at + kAlignment - 1) / kAlignment * kAlignment; }

uint32_t header_checksum(ByteSpan header) {
  return crc32c(header.first(VW_PLANT("store.padding_not_covered") ? kUsedHeader : kChecksumAt));
}

Bytes make_header(const FileIdentity& identity) {
  ByteWriter out;
  out.put_bytes(as_bytes(kHeaderMagic));
  out.put(kFormatVersion);
  out.put(uint32_t{0});  // reader flags
  out.put(uint32_t{0});  // writer flags
  out.put(static_cast<uint32_t>(identity.kind));
  out.put_bytes(identity.database_id);
  out.put(identity.number);
  out.put(uint32_t{0});  // key id
  VW_CHECK(out.size() == kUsedHeader);
  out.pad_to(kHeaderSize);
  out.patch(kChecksumAt, header_checksum(out.span()));
  return out.take();
}

Status check_identity(uint32_t kind, ByteSpan database_id, uint64_t number, const FileIdentity& expected) {
  const auto expected_kind = static_cast<uint32_t>(expected.kind);
  if (kind != expected_kind) {
    return damaged("the file has kind " + std::to_string(kind) + ", expected kind " + std::to_string(expected_kind));
  }
  if (!std::ranges::equal(database_id, expected.database_id) && !VW_PLANT("store.database_id_not_compared")) {
    return damaged("the file belongs to another database");
  }
  if (number != expected.number && !VW_PLANT("store.file_number_not_compared")) {
    return damaged("the file was written as number " + std::to_string(number) + ", expected number " +
                   std::to_string(expected.number));
  }
  return {};
}

}  // namespace

bool header_is_whole(ByteSpan header) {
  ByteReader end(header.last(sizeof(uint32_t)));
  return as_text(header.first(kHeaderMagic.size())) == kHeaderMagic && header_checksum(header) == end.get<uint32_t>();
}

Status check_header(ByteSpan header, const FileIdentity& expected) {
  ByteReader in(header);
  if (as_text(in.get_bytes(kHeaderMagic.size())) != kHeaderMagic) {
    return damaged("not a vecwell file: its first 8 bytes are wrong");
  }
  const auto version = in.get<uint32_t>();
  const auto reader_flags = in.get<uint32_t>();
  static_cast<void>(in.get<uint32_t>());  // writer flags: only a program that changes the file needs them
  const auto kind = in.get<uint32_t>();
  const ByteSpan database_id = in.get_bytes(expected.database_id.size());
  const auto number = in.get<uint64_t>();
  const auto key_id = in.get<uint32_t>();
  ByteReader end(header.last(sizeof(uint32_t)));
  if (header_checksum(header) != end.get<uint32_t>()) return damaged("the header fails its checksum");
  if (version > kFormatVersion && !VW_PLANT("store.newer_version_accepted")) {
    return damaged("format version " + std::to_string(version) + " is newer than this program, which reads version " +
                   std::to_string(kFormatVersion) + ". Open the file with a newer vecwell");
  }
  if (version == 0) return damaged("format version 0 does not exist");
  if (reader_flags != 0 && !VW_PLANT("store.unknown_reader_flag_accepted")) {
    return damaged("the file uses a feature that this program does not know (reader flags " + std::to_string(reader_flags) +
                   "). Open the file with a newer vecwell");
  }
  if (key_id != 0) {
    return damaged("the file is encrypted with key " + std::to_string(key_id) + ", and this program cannot read that");
  }
  return check_identity(kind, database_id, number, expected);
}

std::string file_name(FileKind kind, uint64_t number) {
  if (kind == FileKind::kManifest) return "MANIFEST";
  const std::string digits = std::to_string(number);
  const std::string zeros(digits.size() < 8 ? 8 - digits.size() : 0, '0');
  return zeros + digits + (kind == FileKind::kSegment ? ".seg" : ".graph");
}

ParsedName parse_name(const std::string& name) {
  const ParsedName not_ours{FileKind::kManifest, 0};
  const size_t dot = name.find('.');
  if (dot == std::string::npos) return not_ours;
  const std::string_view ending = std::string_view(name).substr(dot);
  if (ending != ".seg" && ending != ".graph") return not_ours;
  const FileKind kind = ending == ".seg" ? FileKind::kSegment : FileKind::kGraph;
  uint64_t number = 0;
  const auto [stop, error] = std::from_chars(name.data(), name.data() + dot, number);
  if (error != std::errc() || stop != name.data() + dot || number == 0) return not_ours;
  // One spelling for each number. Otherwise two files could claim the same number.
  if (file_name(kind, number) != name && !VW_PLANT("store.other_spellings_accepted")) return not_ours;
  return {kind, number};
}

// --- Writing ---

ContainerWriter::ContainerWriter(std::unique_ptr<File> file, const FileIdentity& identity)
    : file_(std::move(file)), identity_(identity), offset_(kHeaderSize), section_list_(sizeof(uint32_t)) {}

Status ContainerWriter::keep(Status status) {
  if (first_error_.ok() && !VW_PLANT("store.write_error_forgotten")) first_error_ = status;
  return status;
}

Status ContainerWriter::ready() const {
  if (!first_error_.ok()) return first_error_;
  if (finished_) return invalid("the container is already finished");
  return {};
}

// Checks the size that the finished file gets with so many bytes more in its body and section list.
Status ContainerWriter::check_room(uint64_t body_bytes, uint64_t footer_bytes) const {
  const uint64_t footer_at = aligned(offset_ + body_bytes);
  const uint64_t checksums = chunk_count(footer_at - kHeaderSize) * sizeof(uint32_t);
  const uint64_t size = footer_at + section_list_ + footer_bytes + checksums + kTailSize;
  const uint64_t limit = max_file_size(identity_.kind);
  if (size <= limit || VW_PLANT("store.written_size_not_limited")) return {};
  return {Code::kTooLarge, "the file would have " + std::to_string(size) + " bytes, and at most " + std::to_string(limit) +
                               " are possible"};
}

// Writes whole chunks, or the last short one, behind the chunks that are already there.
Status ContainerWriter::write_chunks(ByteSpan bytes) {
  const uint64_t at = kHeaderSize + chunk_checksums_.size() * kChunkSize;
  for (size_t begin = 0; begin < bytes.size(); begin += kChunkSize) {
    chunk_checksums_.push_back(crc32c(bytes.subspan(begin, std::min<size_t>(kChunkSize, bytes.size() - begin))));
  }
  return file_->write_at(at, bytes);
}

Status ContainerWriter::add_to_body(ByteSpan bytes) {
  offset_ += bytes.size();
  while (!bytes.empty()) {
    if (buffer_.empty() && bytes.size() >= kChunkSize) {
      const ByteSpan whole = bytes.first(bytes.size() / kChunkSize * kChunkSize);
      VW_TRY(write_chunks(whole));
      bytes = bytes.subspan(whole.size());
      continue;
    }
    const ByteSpan piece = bytes.first(std::min<size_t>(kChunkSize - buffer_.size(), bytes.size()));
    buffer_.insert(buffer_.end(), piece.begin(), piece.end());
    bytes = bytes.subspan(piece.size());
    if (buffer_.size() == kChunkSize) {
      VW_TRY(write_chunks(buffer_));
      buffer_.clear();
    }
  }
  return {};
}

Status ContainerWriter::pad_body() {
  const std::array<uint8_t, kAlignment> zeros{};
  return add_to_body(ByteSpan(zeros).first(aligned(offset_) - offset_));
}

Status ContainerWriter::begin_section(const std::string& name) {
  VW_TRY(ready());
  if (name.empty() || name.size() > kMaxSectionName) return keep(invalid("a section name has 1 to 128 bytes"));
  if (sections_.size() == kMaxSections) return keep(invalid("a file has at most 4096 sections"));
  if (std::ranges::find(sections_, name, &Section::name) != sections_.end()) {
    return keep(invalid("the section " + name + " exists already"));
  }
  VW_TRY(keep(check_room(0, kSectionEntry + name.size())));
  VW_TRY(keep(pad_body()));
  section_list_ += kSectionEntry + name.size();
  sections_.push_back({name, offset_, 0});
  return {};
}

Status ContainerWriter::append(ByteSpan bytes) {
  VW_TRY(ready());
  if (sections_.empty()) return keep(invalid("bytes can be added only after begin_section"));
  VW_TRY(keep(check_room(bytes.size(), 0)));
  sections_.back().length += bytes.size();
  return keep(add_to_body(bytes));
}

Status ContainerWriter::add_section(const std::string& name, ByteSpan bytes) {
  VW_TRY(begin_section(name));
  return append(bytes);
}

Status ContainerWriter::write_end() {
  const uint64_t footer_at = offset_;
  ByteWriter out;
  out.put(static_cast<uint32_t>(sections_.size()));
  for (const Section& section : sections_) {
    out.put_string(section.name);
    out.put(section.offset);
    out.put(section.length);
  }
  for (const uint32_t checksum : chunk_checksums_) out.put(checksum);
  const uint64_t footer_length = out.size();
  const uint32_t checksum = crc32c(out.span());
  out.put(footer_at);
  out.put(footer_length);
  out.put(checksum);
  out.put_bytes(as_bytes(kTailMagic));
  offset_ += out.size();

  Status status = file_->write_at(footer_at, out.span());
  const bool skip = VW_PLANT("store.file_not_synced") ||
                    (identity_.kind == FileKind::kManifest && VW_PLANT("store.manifest_not_synced"));
  if (status.ok() && !skip) status = file_->sync(SyncKind::kFull);
  if (!status.ok() && VW_PLANT("store.goes_on_after_error")) static_cast<void>(file_->sync(SyncKind::kFull));
  return status;
}

Status ContainerWriter::finish() {
  VW_TRY(ready());
  VW_TRY(keep(pad_body()));
  if (!buffer_.empty()) VW_TRY(keep(write_chunks(buffer_)));
  buffer_.clear();
  VW_TRY(keep(file_->write_at(0, make_header(identity_))));
  VW_TRY(keep(write_end()));
  finished_ = true;
  return {};
}

// --- Reading ---

Result<ContainerReader> ContainerReader::open(std::unique_ptr<File> file, const FileIdentity& expected) {
  auto layout = load(*file, expected);
  if (!layout.ok()) return layout.status().with_context(file_name(expected.kind, expected.number));
  return ContainerReader(std::make_shared<const Layout>(std::move(layout).value()), std::move(file));
}

Result<ContainerReader> ContainerReader::open_manifest(std::unique_ptr<File> file) {
  FileIdentity expected{FileKind::kManifest, {}, 0};
  Bytes start(kUsedHeader);
  VW_TRY(read_exact(*file, 0, start).with_context(file_name(expected.kind, expected.number)));
  std::ranges::copy(ByteSpan(start).subspan(kDatabaseIdAt, expected.database_id.size()), expected.database_id.begin());
  return open(std::move(file), expected);
}

// Puts the name of the file in front of an error message.
Status ContainerReader::with_name(const Status& status) const {
  return status.ok() ? status : status.with_context(file_name(layout_->identity.kind, layout_->identity.number));
}

Result<ContainerReader::Layout> ContainerReader::load(File& file, const FileIdentity& expected) {
  VW_ASSIGN(const uint64_t size, file.size());
  if (size < kHeaderSize + sizeof(uint32_t) + kTailSize) {
    return damaged("the file has only " + std::to_string(size) + " bytes, so it is not complete");
  }
  // A sparse file can claim any size, and the size limits the memory for the footer and the sections.
  if (size > max_file_size(expected.kind) && !VW_PLANT("store.claimed_size_not_limited")) {
    return damaged("the file has " + std::to_string(size) + " bytes, and at most " + std::to_string(max_file_size(expected.kind)) +
                   " are possible");
  }
  Bytes header(kHeaderSize);
  VW_TRY(read_exact(file, 0, header));
  VW_TRY(check_header(header, expected));

  Bytes tail(kTailSize);
  const uint64_t tail_at = size - kTailSize;
  VW_TRY(read_exact(file, tail_at, tail));
  ByteReader in(tail);
  const auto footer_at = in.get<uint64_t>();
  const auto footer_length = in.get<uint64_t>();
  const auto checksum = in.get<uint32_t>();
  if (as_text(in.get_bytes(kTailMagic.size())) != kTailMagic) {
    return damaged("the end of the file is missing, so it is not complete");
  }
  uint64_t footer_end = 0;
  if (!add_fits(footer_at, footer_length, footer_end) || footer_end != tail_at) {
    return damaged("the footer does not end where the tail starts");
  }
  if (footer_at < kHeaderSize || footer_at % kAlignment != 0) return damaged("the footer starts at a wrong position");
  // footer_at is below the size of a real file here, so none of this can overflow.
  if (footer_length > kMaxSectionList + chunk_count(footer_at - kHeaderSize) * sizeof(uint32_t)) {
    return damaged("the footer is too long");
  }
  Bytes footer(footer_length);
  VW_TRY(read_exact(file, footer_at, footer));
  if (crc32c(footer) != checksum) return damaged("the footer fails its checksum");
  Layout layout;
  layout.identity = expected;
  layout.file_size = size;
  VW_TRY(layout.parse_footer(footer, footer_at));
  return layout;
}

Status ContainerReader::Layout::parse_footer(ByteSpan footer, uint64_t footer_at) {
  ByteReader in(footer);
  const auto count = in.get<uint32_t>();
  if (count > kMaxSections) return damaged("the footer lists too many sections");
  // Each section has exactly one valid position. No two can then share bytes, so the memory for
  // all sections together is never larger than the file.
  uint64_t next = kHeaderSize;
  for (uint32_t i = 0; i < count; ++i) {
    const std::string_view name = in.get_string(kMaxSectionName);
    const auto offset = in.get<uint64_t>();
    const auto length = in.get<uint64_t>();
    if (!in.ok() || name.empty()) return damaged("the section list in the footer is broken");
    if (!by_name.emplace(name, i).second) return damaged("the footer lists two sections with one name");
    sections.push_back({std::string(name), offset, length});
    if (VW_PLANT("store.section_offset_not_checked")) continue;
    uint64_t end = 0;
    if (offset != next || !add_fits(offset, length, end) || end > footer_at) {
      return damaged("section " + std::to_string(i) + " is not inside of the body, behind the section before it");
    }
    next = aligned(end);
  }
  if (next != footer_at && !VW_PLANT("store.section_offset_not_checked")) return damaged("the body is longer than its sections");
  body_size = footer_at - kHeaderSize;
  const uint64_t chunks = chunk_count(body_size);
  if (in.remaining() != chunks * sizeof(uint32_t)) return damaged("the footer has a wrong number of checksums");
  chunk_checksums.reserve(chunks);
  for (uint64_t i = 0; i < chunks; ++i) chunk_checksums.push_back(in.get<uint32_t>());
  return in.at_end() ? Status() : damaged("the footer is broken");
}

Result<const ContainerReader::Section*> ContainerReader::find(const std::string& name) const {
  const auto it = layout_->by_name.find(name);
  if (it == layout_->by_name.end()) return with_name(damaged("the section " + name + " is missing"));
  return &layout_->sections[it->second];
}

bool ContainerReader::has(const std::string& name) const { return find(name).ok(); }

std::vector<std::string> ContainerReader::names() const {
  std::vector<std::string> out;
  for (const Section& section : layout_->sections) out.push_back(section.name);
  return out;
}

Result<uint64_t> ContainerReader::length(const std::string& name) const {
  VW_ASSIGN(const Section* section, find(name));
  return section->length;
}

uint64_t ContainerReader::chunk_length(uint64_t index) const {
  return std::min(kChunkSize, layout_->body_size - index * kChunkSize);
}

// Reads one whole chunk. out.size() is its length.
Status ContainerReader::read_chunk(uint64_t index, std::span<uint8_t> out) const {
  VW_CHECK(has_file());
  const uint64_t at = kHeaderSize + index * kChunkSize;
  const Status status = read_exact(*file_, at, out);
  if (!status.ok()) return VW_PLANT("store.read_error_called_damage") ? damaged("cannot read") : with_name(status);
  if (crc32c(out) != layout_->chunk_checksums[index] && !VW_PLANT("store.chunk_not_checked")) {
    return with_name(damaged("the bytes " + std::to_string(at) + " to " + std::to_string(at + out.size() - 1) +
                             " fail their checksum"));
  }
  return {};
}

// `offset` is a position in the file. The caller has checked that the range lies in one section.
Status ContainerReader::read_checked(uint64_t offset, std::span<uint8_t> out) const {
  const uint64_t begin = offset - kHeaderSize;
  const uint64_t end = begin + out.size();
  Bytes partial;
  for (uint64_t at = begin; at < end;) {
    const uint64_t index = at / kChunkSize;
    const uint64_t chunk_begin = index * kChunkSize;
    const uint64_t length = chunk_length(index);
    const uint64_t stop = std::min(chunk_begin + length, end);
    const std::span<uint8_t> target = out.subspan(at - begin, stop - at);
    if (target.size() == length) {
      VW_TRY(read_chunk(index, target));
    } else {
      partial.resize(length);
      VW_TRY(read_chunk(index, partial));
      std::ranges::copy(ByteSpan(partial).subspan(at - chunk_begin, target.size()), target.begin());
    }
    at = stop;
  }
  return {};
}

Status ContainerReader::read_into(const std::string& name, std::span<uint8_t> out) const {
  const auto read = [&]() -> Status {
    VW_ASSIGN(const Section* section, find(name));
    if (out.size() != section->length) return invalid("the memory for section " + name + " has the wrong size");
    return read_checked(section->offset, out);
  };
  Status status = read();
  // Whole chunks are read straight into `out`, so a bad one is already there.
  if (!status.ok() && !VW_PLANT("store.damaged_bytes_given_out")) std::ranges::fill(out, uint8_t{0});
  return status;
}

Result<Bytes> ContainerReader::read(const std::string& name) const {
  VW_ASSIGN(const uint64_t size, length(name));
  return read_part(name, 0, size);
}

Result<Bytes> ContainerReader::read_part(const std::string& name, uint64_t offset, uint64_t length) const {
  VW_ASSIGN(const Section* section, find(name));
  uint64_t end = 0;
  if (!add_fits(offset, length, end) || end > section->length) return invalid("the part is outside of section " + name);
  Bytes out(length);
  VW_TRY(read_checked(section->offset + offset, out));
  return out;
}

Result<ContainerReader::Range> ContainerReader::chunk_around(const std::string& section, uint64_t offset) const {
  VW_ASSIGN(const Section* found, find(section));
  if (offset >= found->length) return invalid("the position is outside of section " + section);
  const uint64_t index = (found->offset + offset - kHeaderSize) / kChunkSize;
  const uint64_t begin = std::max(found->offset, kHeaderSize + index * kChunkSize);
  const uint64_t end = std::min(found->offset + found->length, kHeaderSize + (index + 1) * kChunkSize);
  return Range{begin - found->offset, end - begin};
}

Status ContainerReader::check_all() const {
  VW_CHECK(has_file());
  const auto now = load(*file_, layout_->identity);
  if (!now.ok()) return with_name(now.status());
  if (now.value() != *layout_) {
    return with_name(damaged("the file changed after it was opened"));
  }
  Bytes chunk;
  for (uint64_t index = 0; index < layout_->chunk_checksums.size(); ++index) {
    chunk.resize(chunk_length(index));
    VW_TRY(read_chunk(index, chunk));
  }
  return {};
}

}  // namespace vw::store
