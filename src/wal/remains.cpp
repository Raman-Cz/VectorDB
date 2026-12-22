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

// Goes over all blocks and keeps the groups that start outside of every other range. A good group
// owns its range. Without the secret, a block that only looks like the start of a group claims one too.
class Ranges {
 public:
  Ranges(LogRemains& log, std::vector<FoundGroup> found, bool use_claims)
      : log_(log), found_(std::move(found)), use_claims_(use_claims) {}

  void take(ByteSpan block, uint64_t at) {
    const bool good = next_ < found_.size() && found_[next_].at == at;
    if (at < end_) {
      // Inside of a good group this is data of a user. Inside of a claim, nobody knows.
      if (good && claimed_) log_.left_out.push_back({found_[next_], "it starts inside of the damaged group at byte " + std::to_string(start_)});
    } else if (good) {
      log_.groups.push_back(found_[next_]);
      own(at, found_[next_].bytes, false);
    } else if (use_claims_ && !VW_PLANT("wal.claim_ignored")) {
      // The length may reach over the end of the file: the file can be cut.
      const auto claim = parse_group_header(block, kGroupHeaderSize + kMaxPayload, {{}, {}, false}, {log_.number, at});
      if (claim.has_value()) own(at, kGroupHeaderSize + claim->length, true);
    }
    if (good) ++next_;
  }

 private:
  void own(uint64_t at, uint64_t bytes, bool is_claim) {
    start_ = at;
    end_ = at + bytes;
    claimed_ = is_claim;
  }
  LogRemains& log_;
  const std::vector<FoundGroup> found_;  // by position
  const bool use_claims_;
  size_t next_ = 0;
  uint64_t start_ = 0;
  uint64_t end_ = 0;
  bool claimed_ = false;
};

}  // namespace

Result<LogRemains> find_remains(File& file, uint64_t number, const Identity& identity) {
  LogRemains out;
  out.number = number;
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
    if (!out.has_header || group.header.epoch == out.epoch || VW_PLANT("wal.old_epoch_salvaged")) {
      found.push_back(group);
    } else {
      out.left_out.push_back({group, "it has another epoch than the file"});
    }
    return Status();
  };
  const uint64_t first = std::min(kBlockSize, out.size);
  VW_ASSIGN(out.used, scan_groups(file, number, identity, first, out.size, keep));
  std::ranges::sort(found, {}, &FoundGroup::at);

  Ranges ranges(out, std::move(found), !identity.knows_secret);
  Bytes piece;
  for (uint64_t at = first; at < out.used; at += piece.size()) {
    piece.resize(std::min(kPiece, out.size - at));
    VW_TRY(read_fully(file, log_name(number), at, piece));
    for (uint64_t i = 0; i < piece.size(); i += kBlockSize) ranges.take(ByteSpan(piece).subspan(i), at + i);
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
