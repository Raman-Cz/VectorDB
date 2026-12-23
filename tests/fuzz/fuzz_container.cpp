// Target "container": the bytes of a whole container file.
// - Every file is accepted or refused exactly as the table at the top of src/store/container.cpp
//   says. table_accepts() below is a second reader that was made from this table only.
// - Every section that is returned holds the bytes of the file, and each part of it too.
// - check_all() is ok exactly if every chunk has its checksum.
// Random changes almost always stop at a checksum. So the mutator writes all checksums again.
#include <algorithm>

#include "fuzz_files.h"
#include "fuzz_mutations.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

constexpr store::FileIdentity kSegmentFile = {store::FileKind::kSegment, kDatabase, 34};

template <class T>
T number_at(ByteSpan bytes, size_t at) {
  return ByteReader(bytes.subspan(at)).get<T>();
}

struct Tail {
  uint64_t footer_at = 0;
  uint64_t footer_bytes = 0;
  // The footer lies between a header and the tail.
  bool fits(size_t file_bytes) const {
    const uint64_t end = file_bytes - kTailBytes;
    return footer_at >= kHeaderBytes && footer_at <= end && footer_bytes == end - footer_at;
  }
};
Tail tail_of(ByteSpan file) {
  return {number_at<uint64_t>(file, file.size() - kTailBytes), number_at<uint64_t>(file, file.size() - kTailBytes + 8)};
}

// --- The second reader ---

bool header_is_right(ByteSpan file, const store::FileIdentity& identity) {
  const Bytes right = header_bytes(identity);
  const ByteSpan header = file.first(kHeaderBytes);
  // The writer flags (16 to 19) and the zeros from 52 on are not compared, only covered.
  return std::ranges::equal(header.first(16), ByteSpan(right).first(16)) &&
         std::ranges::equal(header.subspan(20, 32), ByteSpan(right).subspan(20, 32)) &&
         crc32c(header.first(kHeaderBytes - 4)) == number_at<uint32_t>(header, kHeaderBytes - 4);
}

// The sections of the footer. False: a rule of the table is broken.
bool read_footer(ByteSpan footer, uint64_t footer_at, std::vector<Entry>& entries, Bytes& checksums) {
  ByteReader in(footer);
  const auto count = in.get<uint32_t>();
  if (count > 4096) return false;
  uint64_t next = kHeaderBytes;
  for (uint32_t i = 0; i < count; ++i) {
    const std::string name(as_text(in.get_bytes(in.get<uint32_t>())));
    const auto offset = in.get<uint64_t>();
    const auto length = in.get<uint64_t>();
    if (!in.ok() || name.empty() || name.size() > 128 || offset != next) return false;
    if (length > footer_at - offset || std::ranges::find(entries, name, &Entry::name) != entries.end()) return false;
    entries.push_back({name, offset, length});
    next = (offset + length + 63) / 64 * 64;
  }
  if (next != footer_at) return false;
  const ByteSpan rest = in.get_bytes(in.remaining());
  checksums.assign(rest.begin(), rest.end());
  return in.ok() && checksums.size() == (footer_at - kHeaderBytes + kChunk - 1) / kChunk * 4;
}

bool table_accepts(ByteSpan file, const store::FileIdentity& identity, std::vector<Entry>& entries, Bytes& checksums) {
  if (file.size() < kHeaderBytes + 4 + kTailBytes || !header_is_right(file, identity)) return false;
  if (as_text(file.last(8)) != "vecwellE") return false;
  const Tail tail = tail_of(file);
  if (!tail.fits(file.size()) || tail.footer_at % 64 != 0) return false;
  const ByteSpan footer = file.subspan(tail.footer_at, tail.footer_bytes);
  return crc32c(footer) == number_at<uint32_t>(file, file.size() - 12) &&
         read_footer(footer, tail.footer_at, entries, checksums);
}

// --- The comparison ---

// True if every chunk between the two positions has the checksum of the footer.
bool chunks_are_right(ByteSpan body, const Bytes& checksums, uint64_t begin, uint64_t end) {
  const Bytes right = chunk_checksums(body);
  for (uint64_t chunk = begin / kChunk; chunk * kChunk < end; ++chunk) {
    if (std::memcmp(right.data() + chunk * 4, checksums.data() + chunk * 4, 4) != 0) return false;
  }
  return true;
}

void compare_part(const store::ContainerReader& reader, const Entry& entry, ByteSpan body, const Bytes& checksums,
                  uint64_t offset, uint64_t length) {
  const auto part = reader.read_part(entry.name, offset, length);
  if (offset > entry.length || length > entry.length - offset) {
    VW_CHECK(part.status().code() == Code::kInvalidArgument);
    return;
  }
  const uint64_t begin = entry.offset - kHeaderBytes + offset;
  const bool right = length == 0 || chunks_are_right(body, checksums, begin, begin + length);
  VW_CHECK(part.ok() == right);
  if (right) VW_CHECK(std::ranges::equal(part.value(), body.subspan(begin, length)));
  if (!right) VW_CHECK(part.status().code() == Code::kDamaged);
}

void compare(const std::shared_ptr<const Bytes>& file, const store::FileIdentity& identity, bool as_manifest) {
  std::vector<Entry> entries;
  Bytes checksums;
  const bool expected = table_accepts(*file, identity, entries, checksums);
  auto input = std::make_unique<BytesFile>(file);
  const auto reader = as_manifest ? store::ContainerReader::open_manifest(std::move(input))
                                  : store::ContainerReader::open(std::move(input), identity);
  VW_CHECK(reader.ok() == expected);
  if (!expected) {
    VW_CHECK(reader.status().code() == Code::kDamaged);
    return;
  }
  const ByteSpan body = ByteSpan(*file).subspan(kHeaderBytes, tail_of(*file).footer_at - kHeaderBytes);
  VW_CHECK(reader->check_all().ok() == chunks_are_right(body, checksums, 0, body.size()));
  VW_CHECK(reader->names().size() == entries.size());
  VW_CHECK(!reader->has("a name that is longer than the limit" + std::string(128, '.')));
  // A file can have 4,096 sections. The first ones and the last one are enough.
  for (size_t i = 0; i < entries.size(); i += i < 16 ? 1 : std::max<size_t>(entries.size() - 1 - i, 1)) {
    const Entry& entry = entries[i];
    VW_CHECK(reader->has(entry.name) && reader->length(entry.name).value() == entry.length);
    compare_part(reader.value(), entry, body, checksums, 0, entry.length);
    compare_part(reader.value(), entry, body, checksums, entry.length / 3, entry.length / 2);
    compare_part(reader.value(), entry, body, checksums, entry.length, 1);
    compare_part(reader.value(), entry, body, checksums, 1, UINT64_MAX);
    Bytes target(entry.length, 0xAA);
    const Status read = reader->read_into(entry.name, target);
    if (!read.ok()) VW_CHECK(std::ranges::all_of(target, [](uint8_t byte) { return byte == 0; }));
  }
}

// --- The mutator ---

void repair_header(Bytes& file) {
  if (file.size() < kHeaderBytes) return;
  const uint32_t checksum = crc32c(ByteSpan(file).first(kHeaderBytes - 4));
  std::memcpy(file.data() + kHeaderBytes - 4, &checksum, 4);
}

// Writes the chunk checksums, the footer checksum and the tail again.
void repair_end(Bytes& file) {
  if (file.size() < kHeaderBytes + kTailBytes) return;
  const Tail tail = tail_of(file);
  if (!tail.fits(file.size())) return;
  Bytes footer(file.begin() + static_cast<std::ptrdiff_t>(tail.footer_at), file.end() - kTailBytes);
  file.resize(tail.footer_at);
  const Bytes chunks = chunk_checksums(ByteSpan(file).subspan(kHeaderBytes));
  if (footer.size() >= chunks.size()) std::ranges::copy(chunks, footer.end() - static_cast<std::ptrdiff_t>(chunks.size()));
  add_end(file, footer);
}

// The sections of a file that has only correct lengths, and what is there of any other.
Sections known_sections(ByteSpan file) {
  Sections sections;
  if (file.size() < kHeaderBytes + kTailBytes) return sections;
  const Tail tail = tail_of(file);
  if (!tail.fits(file.size())) return sections;
  ByteReader in(file.subspan(tail.footer_at, tail.footer_bytes));
  for (uint32_t left = std::min(in.get<uint32_t>(), 64U); left > 0; --left) {
    Section section{std::string(in.get_string(1024)), {}};
    const auto offset = in.get<uint64_t>();
    const auto length = in.get<uint64_t>();
    if (!in.ok()) break;
    if (offset <= tail.footer_at && length <= tail.footer_at - offset) {
      section.bytes.assign(file.begin() + static_cast<std::ptrdiff_t>(offset), file.begin() + static_cast<std::ptrdiff_t>(offset + length));
    }
    sections.push_back(std::move(section));
  }
  return sections;
}

void change_footer(Bytes& file, Rng& random) {
  if (file.size() < kHeaderBytes + kTailBytes) return;
  const Tail tail = tail_of(file);
  if (!tail.fits(file.size())) return;
  Bytes footer(file.begin() + static_cast<std::ptrdiff_t>(tail.footer_at), file.end() - kTailBytes);
  if (pick(random, 2) == 0) {
    change_number(footer, random);
  } else {
    mutate_bytes(footer, 32);
  }
  file.resize(tail.footer_at);
  add_end(file, footer);
}

void change_tail(Bytes& file, Rng& random) {
  if (file.size() < kTailBytes) return;
  Bytes numbers(file.end() - kTailBytes, file.end() - 12);  // position and length of the footer
  change_number(numbers, random);
  std::ranges::copy(numbers, file.end() - kTailBytes);
}

void change_header(Bytes& file, Rng& random) {
  if (file.size() < kHeaderBytes) return;
  Bytes used(file.begin(), file.begin() + kUsedHeader);
  if (pick(random, 2) == 0) {
    change_number(used, random);
  } else {
    LLVMFuzzerMutate(used.data(), used.size(), used.size());
  }
  std::ranges::copy(used, file.begin());
  repair_header(file);
}

// A correct file with other sections. Sometimes one of them grows over the end of a chunk.
Bytes with_other_sections(const Bytes& file, Rng& random, size_t room) {
  Sections sections = known_sections(file);
  change_sections(sections, random, room);
  if (pick(random, 16) == 0 && !sections.empty() && room > 2 * kChunk) {
    sections[pick(random, sections.size())].bytes.resize(kChunk - 70 + pick(random, 140), 0x5A);
  }
  const bool manifest = file.size() > 20 && file[20] == 1;
  return container_bytes(sections, manifest ? store::FileIdentity{store::FileKind::kManifest, kDatabase, 0} : kSegmentFile);
}

}  // namespace

extern "C" size_t LLVMFuzzerCustomMutator(uint8_t* data, size_t size, size_t max_size, unsigned int seed) {
  Rng random(seed);
  Bytes file(data, data + size);
  const size_t room = max_size - std::min(size, max_size);
  switch (pick(random, 8)) {
    case 0: return LLVMFuzzerMutate(data, size, max_size);  // the checksums are wrong then
    case 1:
      mutate_bytes(file, 0);
      repair_header(file);
      repair_end(file);
      break;
    case 2: change_header(file, random); break;
    case 3:
    case 4: change_footer(file, random); break;
    case 5: change_tail(file, random); break;
    default: file = with_other_sections(file, random, room); break;
  }
  return give_back(file, data, size, max_size);
}

extern "C" size_t LLVMFuzzerCustomCrossOver(const uint8_t* data, size_t size, const uint8_t* other, size_t other_size,
                                            uint8_t* out, size_t max_size, unsigned int seed) {
  Rng random(seed);
  Sections sections = known_sections({data, size});
  cross_sections(sections, known_sections({other, other_size}), random);
  return give_back(container_bytes(sections, kSegmentFile), out, 0, max_size);
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const auto file = std::make_shared<const Bytes>(data, data + size);
  compare(file, kSegmentFile, false);
  // A manifest says itself which database it belongs to.
  store::FileIdentity manifest{store::FileKind::kManifest, {}, 0};
  if (size >= kUsedHeader) std::copy_n(data + 24, manifest.database_id.size(), manifest.database_id.begin());
  compare(file, manifest, true);
  return 0;
}
