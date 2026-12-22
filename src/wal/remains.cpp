#include "wal/remains.h"

#include <algorithm>

#include "base/checksum.h"
#include "base/plant.h"
#include "wal/layout.h"

namespace vw::wal {
namespace {

constexpr uint64_t kPiece = uint64_t{1} << 20;  // read at once; a multiple of the block size

Result<Bytes> read_header_block(File& file) {
  VW_ASSIGN(const uint64_t size, file.size());
  Bytes block(std::min(size, kBlockSize));
  VW_TRY(read_exact(file, 0, block));
  return block;
}

}  // namespace

std::optional<Identity> identity_of_log(File& file) {
  const auto block = read_header_block(file);
  return block.ok() ? identity_in(block.value()) : std::nullopt;
}

Result<LogRemains> find_remains(File& file, uint64_t number, const Identity& identity) {
  LogRemains out;
  out.number = number;
  VW_ASSIGN(const uint64_t whole_size, file.size());
  const uint64_t size = std::min(whole_size, kMaxLogSize);
  out.too_long = whole_size > kMaxLogSize;
  VW_ASSIGN(const Bytes block, read_header_block(file));
  const ParsedFileHeader parsed = parse_file_header(block, identity, number);
  out.has_header = parsed.state == ParsedFileHeader::State::kValid;
  out.header_problem = parsed.problem;
  if (!out.has_header && identity_in(block).has_value()) return damaged(log_name(number) + ": " + parsed.problem);
  out.first_group = parsed.header.first_group;

  std::vector<FoundGroup> found;
  const auto keep = [&](const FoundGroup& group) {
    if (!out.has_header || group.header.epoch == parsed.header.epoch || VW_PLANT("wal.old_epoch_salvaged")) found.push_back(group);
    return Status();
  };
  VW_ASSIGN(out.used, scan_groups(file, number, identity, std::min(kBlockSize, size), size, keep));
  std::ranges::sort(found, {}, &FoundGroup::at);
  // Only a file that somebody made on purpose has a group inside of another one. Without this rule,
  // each block could cost the reader 65 MiB.
  uint64_t end = 0;
  for (const FoundGroup& group : found) {
    if (group.at < end && !VW_PLANT("wal.group_inside_a_group_accepted")) continue;
    out.groups.push_back(group);
    end = group.at + group.bytes;
  }
  return out;
}

void remove_dropped_groups(std::vector<LogRemains>& logs) {
  uint64_t limit = ~uint64_t{0};
  for (auto log = logs.rbegin(); log != logs.rend(); ++log) {
    if (!VW_PLANT("wal.dropped_groups_salvaged")) std::erase_if(log->groups, [&](const FoundGroup& group) { return group.header.group >= limit; });
    // After a power cut, an empty log can show the header of an older one. Its number says nothing.
    if (log->groups.empty() && !VW_PLANT("wal.empty_log_drops_groups")) continue;
    limit = std::min(limit, log->has_header ? log->first_group : log->groups.front().header.group);
  }
}

Result<uint64_t> count_possible_groups(File& file) {
  VW_ASSIGN(const uint64_t size, file.size());
  uint64_t count = 0;
  Bytes piece;
  for (uint64_t at = kBlockSize; at < std::min(size, kMaxLogSize); at += piece.size()) {
    piece.resize(std::min(kPiece, size - at));
    VW_TRY(read_exact(file, at, piece));
    for (uint64_t i = 0; i < piece.size(); i += kBlockSize) count += looks_like_group(ByteSpan(piece).subspan(i)) ? 1 : 0;
  }
  return count;
}

Result<Bytes> read_group(File& file, uint64_t number, const Identity& identity, const FoundGroup& group) {
  Bytes bytes(group.bytes);
  VW_TRY(read_exact(file, group.at, bytes).with_context(log_name(number)));
  const auto parsed = parse_group_header(bytes, bytes.size(), identity, {number, group.at});
  const bool same = parsed.has_value() && parsed->length + kGroupHeaderSize == bytes.size() &&
                    crc32c(ByteSpan(bytes).subspan(kGroupChecksumFrom)) == parsed->checksum;
  if (!same) return damaged(log_name(number) + " at byte " + std::to_string(group.at) + ": the group changed after it was found");
  bytes.erase(bytes.begin(), bytes.begin() + kGroupHeaderSize);
  return bytes;
}

}  // namespace vw::wal
