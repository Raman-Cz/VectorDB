// Log file, format version 1. Integers are little-endian. A position counts bytes from the start
// of the header or of the group.
//
// | Part   | Position in the file                     | Bytes                                       |
// |--------|------------------------------------------|---------------------------------------------|
// | Header | 0                                        | 4096                                        |
// | Groups | 4096, then the end of the group before   | 64 + length, plus zeros up to a multiple of 4096 |
//
// File header. Magic, format version, reader flags and checksum stay at these positions in every
// later version. They are at the same positions as in the container file.
//
// | Position | Bytes | Field          | Rule                                                       |
// |----------|-------|----------------|------------------------------------------------------------|
// | 0        | 8     | magic          | the letters "vecwellL"                                     |
// | 8        | 4     | format version | 1                                                          |
// | 12       | 4     | reader flags   | 0. A reader refuses each bit that it does not know         |
// | 16       | 4     | writer flags   | 0. A reader ignores them                                   |
// | 20       | 4     | zero           | a reader ignores it                                        |
// | 24       | 16    | database id    | equal to the id in the manifest                            |
// | 40       | 8     | file number    | equal to the number in the file name                       |
// | 48       | 8     | epoch          | equal to the epoch of every group in this file             |
// | 56       | 8     | first group    | the number of the first group in this file, at least 1     |
// | 64       | 16    | secret         | equal to the secret in the manifest. A salvage without a manifest takes it from here |
// | 80       | 4012  | zeros          | a reader ignores them. The checksum covers them            |
// | 4092     | 4     | checksum       | CRC32C of the bytes 0 to 4091                              |
//
// Group. It starts at a multiple of 4096.
//
// | Position | Bytes  | Field         | Rule                                                       |
// |----------|--------|---------------|------------------------------------------------------------|
// | 0        | 4      | magic         | the letters "vwlg"                                         |
// | 4        | 4      | checksum      | CRC32C of the bytes 8 to 63 + length. It finds damage      |
// | 8        | 4      | length        | payload bytes, at most 68157440 (65 MiB)                   |
// | 12       | 4      | count         | requests in the payload. 0 means a seal                    |
// | 16       | 8      | epoch         | equal to the epoch in the file header                      |
// | 24       | 8      | group         | one more than the group before, also across files. At most 2^64 - 2 |
// | 32       | 8      | first seq     | seq of the first request. For a seal, seq of the next one  |
// | 40       | 8      | durable group | every group up to this one was safe when this one was written |
// | 48       | 8      | time          | wall clock, milliseconds since 1970                        |
// | 56       | 8      | proof         | SipHash-2-4, see below                                     |
// | 64       | length | payload       | any bytes                                                  |
// |          |        | zeros         | up to the next multiple of 4096. No checksum covers them. A reader ignores them, and they can be missing at the end of the file |
//
// Proof of a group: SipHash-2-4 of these 64 bytes. The key is the secret of the database. The last two parts are not stored in the group. So nobody without the secret can make a
// group, and a copy of a group is not valid at any other place.
//
// | Bytes | Part                                  |
// |-------|---------------------------------------|
// | 48    | the bytes 8 to 55 of the group        |
// | 8     | the file number                       |
// | 8     | the position of the group in the file |
#include "wal/layout.h"

#include <algorithm>
#include <charconv>
#include <string_view>

#include "base/check.h"
#include "base/checksum.h"
#include "base/plant.h"

namespace vw::wal {
namespace {

constexpr std::string_view kFileMagic = "vecwellL";
constexpr std::string_view kGroupMagic = "vwlg";
constexpr std::string_view kEnding = ".wal";
constexpr uint32_t kFormatVersion = 1;
constexpr uint64_t kUsedFileHeader = 80;
constexpr uint64_t kFileChecksumAt = kBlockSize - 4;
constexpr uint64_t kDatabaseIdAt = 24;
constexpr uint64_t kSecretAt = 64;
constexpr uint64_t kProofAt = 56;  // in a group

ParsedFileHeader wrong(std::string problem) {
  return {ParsedFileHeader::State::kWrong, {}, std::move(problem)};
}
ParsedFileHeader refused(std::string problem) {
  return {ParsedFileHeader::State::kRefused, {}, std::move(problem)};
}

// The checksum of a file header. `block` has the whole block.
bool is_whole(ByteSpan block) {
  ByteReader end(block.subspan(kFileChecksumAt, sizeof(uint32_t)));
  return crc32c(block.first(kFileChecksumAt)) == end.get<uint32_t>();
}

// `fields` are the bytes 8 to 55 of a group.
uint64_t make_proof(const Identity& identity, const Place& place, ByteSpan fields) {
  ByteWriter covered;
  covered.put_bytes(fields);
  const bool no_place = VW_PLANT("wal.place_left_out");
  covered.put(no_place ? 0 : place.file_number);
  covered.put(no_place ? 0 : place.at);
  return siphash(covered.span(), VW_PLANT("wal.secret_left_out") ? HashKey{} : identity.secret);
}

}  // namespace

std::string log_name(uint64_t number) {
  const std::string digits = std::to_string(number);
  return std::string(digits.size() < 8 ? 8 - digits.size() : 0, '0') + digits + std::string(kEnding);
}

uint64_t log_number(const std::string& name) {
  if (name.size() <= kEnding.size() || !name.ends_with(kEnding)) return 0;
  const char* const stop = name.data() + name.size() - kEnding.size();
  uint64_t number = 0;
  const auto [end, error] = std::from_chars(name.data(), stop, number);
  if (error != std::errc() || end != stop) return 0;
  // One spelling for each number. Otherwise two files could claim the same number.
  return log_name(number) == name ? number : 0;
}

Bytes make_file_header(const Identity& identity, const FileHeader& header) {
  ByteWriter out;
  out.put_bytes(as_bytes(kFileMagic));
  out.put(kFormatVersion);
  out.put(uint32_t{0});  // reader flags
  out.put(uint32_t{0});  // writer flags
  out.put(uint32_t{0});
  out.put_bytes(identity.database_id);
  out.put(header.number);
  out.put(header.epoch);
  out.put(header.first_group);
  VW_CHECK(out.size() == kSecretAt);
  out.put_bytes(identity.secret);
  VW_CHECK(out.size() == kUsedFileHeader);
  out.pad_to(kBlockSize);
  out.patch(kFileChecksumAt, crc32c(out.span().first(kFileChecksumAt)));
  return out.take();
}

ParsedFileHeader parse_file_header(ByteSpan block, const Identity& identity, uint64_t expected_number) {
  if (block.size() < kBlockSize) return wrong("the file has only " + std::to_string(block.size()) + " bytes");
  ByteReader in(block);
  if (as_text(in.get_bytes(kFileMagic.size())) != kFileMagic) return wrong("its first 8 bytes are not those of a log");
  const auto version = in.get<uint32_t>();
  const auto reader_flags = in.get<uint32_t>();
  static_cast<void>(in.get<uint32_t>());  // writer flags: we never change an existing log
  static_cast<void>(in.get<uint32_t>());
  const ByteSpan database_id = in.get_bytes(identity.database_id.size());
  FileHeader header;
  header.number = in.get<uint64_t>();
  header.epoch = in.get<uint64_t>();
  header.first_group = in.get<uint64_t>();
  const ByteSpan secret = in.get_bytes(identity.secret.size());
  if (!is_whole(block)) return wrong("the header fails its checksum");
  // From here on the header is complete, exactly as somebody wrote it.
  if (version != kFormatVersion) {
    return refused("it has format version " + std::to_string(version) + ", and this program reads version " +
                   std::to_string(kFormatVersion));
  }
  if (reader_flags != 0) {
    return refused("it uses a feature that this program does not know (reader flags " + std::to_string(reader_flags) + ")");
  }
  if (!std::ranges::equal(database_id, identity.database_id)) return wrong("it belongs to another database");
  if (!std::ranges::equal(secret, identity.secret) && !VW_PLANT("wal.other_secret_accepted")) return wrong("it has the secret of another database");
  if (header.number != expected_number) return wrong("it was written as " + log_name(header.number));
  if (header.first_group == 0 || header.first_group > kLastGroup) return refused("its first group number is impossible");
  return {ParsedFileHeader::State::kValid, header, ""};
}

std::optional<Identity> identity_in(ByteSpan block) {
  if (block.size() < kBlockSize || as_text(block.first(kFileMagic.size())) != kFileMagic || !is_whole(block)) return std::nullopt;
  Identity identity{};
  std::ranges::copy(block.subspan(kDatabaseIdAt, identity.database_id.size()), identity.database_id.begin());
  std::ranges::copy(block.subspan(kSecretAt, identity.secret.size()), identity.secret.begin());
  return identity;
}

bool looks_like_group(ByteSpan block) {
  return block.size() >= kGroupMagic.size() && as_text(block.first(kGroupMagic.size())) == kGroupMagic;
}

Bytes make_group(const Identity& identity, const Place& place, const GroupHeader& header, ByteSpan payload) {
  VW_CHECK(payload.size() <= kMaxPayload);
  ByteWriter out;
  out.put_bytes(as_bytes(kGroupMagic));
  out.put(uint32_t{0});  // the checksum comes last, because it covers the proof
  out.put(static_cast<uint32_t>(payload.size()));
  out.put(header.count);
  out.put(header.epoch);
  out.put(header.group);
  out.put(header.first_seq);
  out.put(header.durable_group);
  out.put(header.time_ms);
  VW_CHECK(out.size() == kProofAt);
  out.put(make_proof(identity, place, out.span().subspan(kGroupChecksumFrom)));
  VW_CHECK(out.size() == kGroupHeaderSize);
  out.patch(4, crc32c(payload, crc32c(out.span().subspan(kGroupChecksumFrom))));
  // One allocation of the final size. A payload can have 65 MiB, and a growing buffer would need twice that.
  Bytes group(round_up_to_block(kGroupHeaderSize + payload.size()));
  std::ranges::copy(out.span(), group.begin());
  std::ranges::copy(payload, group.begin() + kGroupHeaderSize);
  return group;
}

std::optional<ParsedGroupHeader> parse_group_header(ByteSpan block, uint64_t available, const Identity& identity,
                                                    const Place& place) {
  if (available < kGroupHeaderSize) return std::nullopt;
  ByteReader in(block);
  if (as_text(in.get_bytes(kGroupMagic.size())) != kGroupMagic) return std::nullopt;
  ParsedGroupHeader group;
  group.checksum = in.get<uint32_t>();
  group.length = in.get<uint32_t>();
  group.header.count = in.get<uint32_t>();
  group.header.epoch = in.get<uint64_t>();
  group.header.group = in.get<uint64_t>();
  group.header.first_seq = in.get<uint64_t>();
  group.header.durable_group = in.get<uint64_t>();
  group.header.time_ms = in.get<uint64_t>();
  const auto proof = in.get<uint64_t>();
  if (!in.ok() || group.length > kMaxPayload || group.length > available - kGroupHeaderSize) return std::nullopt;
  if (group.header.group > kLastGroup) return std::nullopt;
  if (VW_PLANT("wal.proof_not_checked")) return group;
  if (proof != make_proof(identity, place, block.subspan(kGroupChecksumFrom, kProofAt - kGroupChecksumFrom))) return std::nullopt;
  return group;
}

}  // namespace vw::wal
