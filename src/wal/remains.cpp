#include "wal/remains.h"

#include <algorithm>

#include "base/checksum.h"
#include "base/plant.h"
#include "wal/layout.h"

namespace vw::wal {
namespace {

Result<Bytes> read_header_block(File& file) {
  VW_ASSIGN(const uint64_t size, file.size());
  Bytes block(std::min(size, kBlockSize));
  VW_TRY(read_exact(file, 0, block));
  return block;
}

}  // namespace

Result<LogRemains> find_remains(File& file, uint64_t number, const Identity& identity) {
  LogRemains out;
  VW_ASSIGN(const uint64_t size, file.size());
  out.size = std::min(size, kMaxLogSize);
  VW_ASSIGN(const Bytes block, read_header_block(file));
  const ParsedFileHeader parsed = parse_file_header(block, identity, number);
  out.has_header = parsed.state == ParsedFileHeader::State::kValid;
  out.header_problem = parsed.problem;
  if (!out.has_header && database_id_in(block).has_value()) return damaged(log_name(number) + ": " + parsed.problem);
  out.epoch = parsed.header.epoch;
  out.first_group = parsed.header.first_group;
  std::vector<FoundGroup> found;
  const auto keep = [&](const FoundGroup& group) {
    if (!out.has_header || group.header.epoch == out.epoch || VW_PLANT("wal.old_epoch_salvaged")) found.push_back(group);
    return Status();
  };
  VW_ASSIGN(out.used, scan_groups(file, number, identity, std::min(kBlockSize, out.size), out.size, keep));
  std::ranges::sort(found, {}, &FoundGroup::at);
  uint64_t end = 0;
  for (const FoundGroup& group : found) {
    if (group.at < end && !VW_PLANT("wal.copy_inside_a_group_accepted")) continue;
    out.groups.push_back(group);
    end = group.at + group.bytes;
  }
  return out;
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

std::optional<Id16> database_id_of_log(File& file) {
  const auto block = read_header_block(file);
  return block.ok() ? database_id_in(block.value()) : std::nullopt;
}

}  // namespace vw::wal
