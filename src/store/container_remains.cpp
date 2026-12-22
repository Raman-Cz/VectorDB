// How to open a container that a normal open refuses.
//
// The header only says which file this is, so a damaged one can be ignored. The footer holds the
// list of the sections and one checksum for each chunk. If it fails its own checksum, one wrong bit
// is most likely in the checksum of one chunk. Then only this chunk is lost. The list itself has
// strict rules: each section starts where the one before it ends. So a wrong position or length is
// noticed. A wrong name gives a section that nobody asks for.
#include <algorithm>
#include <optional>

#include "base/checksum.h"
#include "base/plant.h"
#include "store/container_format.h"

namespace vw::store {
namespace {

struct FooterPlace {
  uint64_t at = 0;
  uint64_t length = 0;
};

// The two numbers in the tail say the same thing twice, because the footer ends where the tail
// starts. So one wrong number can be found with the other one.
std::vector<FooterPlace> possible_places(uint64_t tail_at, uint64_t footer_at, uint64_t footer_length) {
  std::vector<FooterPlace> places;
  if (footer_at < tail_at) places.push_back({footer_at, tail_at - footer_at});
  if (footer_length <= tail_at) places.push_back({tail_at - footer_length, footer_length});
  std::erase_if(places, [](const FooterPlace& place) {
    return place.at < kHeaderSize || place.at % kAlignment != 0 ||
           place.length > kMaxSectionList + chunk_count(place.at - kHeaderSize) * sizeof(uint32_t);
  });
  return places;
}

}  // namespace

std::optional<Id16> database_id_of_file(File& file) {
  Bytes header(kHeaderSize);
  if (!read_exact(file, 0, header).ok() || !header_is_whole(header)) return std::nullopt;
  Id16 id{};
  std::ranges::copy(ByteSpan(header).subspan(kDatabaseIdAt, id.size()), id.begin());
  return id;
}

Result<ContainerReader> ContainerReader::load_damaged(File& file, const FileIdentity& expected, std::vector<std::string>& faults) {
  VW_ASSIGN(const uint64_t size, file.size());
  if (size < kHeaderSize + sizeof(uint32_t) + kTailSize) return damaged("the file has only " + std::to_string(size) + " bytes");
  if (size > max_file_size(expected.kind)) return damaged("the file has " + std::to_string(size) + " bytes, and that is too many");
  Bytes header(kHeaderSize);
  VW_TRY(read_exact(file, 0, header));
  const Status identity = check_header(header, expected);
  if (!identity.ok()) {
    if (header_is_whole(header) && !VW_PLANT("store.other_file_salvaged")) return identity;
    faults.push_back("bytes 0 to 4095 (the header) are damaged. Nothing is lost by that");
  }

  Bytes tail(kTailSize);
  const uint64_t tail_at = size - kTailSize;
  VW_TRY(read_exact(file, tail_at, tail));
  ByteReader in(tail);
  const auto footer_at = in.get<uint64_t>();
  const auto footer_length = in.get<uint64_t>();
  const auto checksum = in.get<uint32_t>();
  const bool good_tail = as_text(in.get_bytes(kTailMagic.size())) == kTailMagic && footer_at < tail_at && footer_length == tail_at - footer_at;
  for (const FooterPlace& place : possible_places(tail_at, footer_at, footer_length)) {
    Bytes footer(place.length);
    VW_TRY(read_exact(file, place.at, footer));
    ContainerReader reader;
    reader.identity_ = expected;
    reader.file_size_ = size;
    if (!reader.parse_footer(footer, place.at).ok()) continue;
    if (!good_tail || crc32c(footer) != checksum) {
      faults.push_back("bytes " + std::to_string(place.at) + " to " + std::to_string(size - 1) +
                       " (the footer) are damaged. The list of the sections in it is usable");
    }
    return reader;
  }
  return damaged("the footer at the end is damaged or missing. Without it, nobody can tell good bytes from bad ones");
}

Result<ContainerReader> ContainerReader::open_damaged(std::unique_ptr<File> file, const FileIdentity& expected,
                                                      std::vector<std::string>& faults) {
  auto reader = load_damaged(*file, expected, faults);
  if (!reader.ok()) return reader.status().with_context(file_name(expected.kind, expected.number));
  reader->file_ = std::move(file);
  return reader;
}

std::vector<ContainerReader::BadPart> ContainerReader::find_bad_parts() const {
  std::vector<BadPart> parts;
  Bytes chunk;
  for (uint64_t index = 0; index < chunk_checksums_.size(); ++index) {
    chunk.resize(chunk_length(index));
    if (read_chunk(index, chunk).ok()) continue;
    const uint64_t at = kHeaderSize + index * kChunkSize;
    if (parts.empty() || parts.back().at + parts.back().bytes != at) parts.push_back({at, 0, {}});
    parts.back().bytes += chunk.size();
  }
  // Both lists rise, so one walk over them is enough, however many parts are bad.
  size_t first = 0;
  for (BadPart& part : parts) {
    while (first < sections_.size() && sections_[first].offset + sections_[first].length <= part.at) ++first;
    for (size_t i = first; i < sections_.size() && sections_[i].offset < part.at + part.bytes; ++i) {
      if (sections_[i].length > 0) part.sections.push_back(sections_[i].name);
    }
  }
  return parts;
}

Result<ContainerReader::Range> ContainerReader::chunk_around(const std::string& section, uint64_t offset) const {
  VW_ASSIGN(const Section* found, find(section));
  if (offset >= found->length) return invalid("the position is outside of section " + section);
  const uint64_t index = (found->offset + offset - kHeaderSize) / kChunkSize;
  const uint64_t begin = std::max(found->offset, kHeaderSize + index * kChunkSize);
  const uint64_t end = std::min(found->offset + found->length, kHeaderSize + (index + 1) * kChunkSize);
  return Range{begin - found->offset, end - begin};
}

Result<uint64_t> ContainerReader::position_of(const std::string& section) const {
  VW_ASSIGN(const Section* found, find(section));
  return found->offset;
}

}  // namespace vw::store
