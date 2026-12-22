// read_logs: which groups can be trusted, and when to refuse.
//
// The reading has two phases. First it reads groups in order. At the first bad group, called B
// here as in the design, it stops to believe anything and only looks for a proof that B was safe
// once. A proof means that confirmed data is damaged. Without one, B is the torn end of a crash.
#include <algorithm>
#include <utility>
#include <vector>

#include "base/checksum.h"
#include "base/plant.h"
#include "wal/layout.h"
#include "wal/scan.h"
#include "wal/wal.h"

namespace vw::wal {
namespace {

struct Log {
  uint64_t number = 0;
  std::string name;
  std::unique_ptr<File> file;
  uint64_t size = 0;
  ParsedFileHeader parsed;
  uint64_t end = kBlockSize;  // position after the last valid group that was read

  bool has_no_group() const { return size <= kBlockSize; }
  bool has_header() const { return parsed.state == ParsedFileHeader::State::kValid; }
  uint64_t epoch() const { return parsed.header.epoch; }
  uint64_t first_group() const { return parsed.header.first_group; }
};

std::string place(const std::string& name, uint64_t at) { return name + " at byte " + std::to_string(at); }
std::string numbered(uint64_t group) { return "group " + std::to_string(group); }

// Reads through one buffer, so that small groups do not cost one system call each. The buffer is
// never larger than one group or 1 MiB, and the caller has checked the length of the group.
class Window {
 public:
  explicit Window(const Log& log) : log_(log) {}
  Result<ByteSpan> get(uint64_t at, uint64_t count) {
    if (at < start_ || at + count > start_ + used_) {
      start_ = at;
      used_ = std::min(std::max(count, kPiece), log_.size - at);
      if (buffer_.size() < used_) buffer_.resize(used_);
      const Status status = read_fully(*log_.file, log_.name, at, std::span(buffer_).first(used_));
      if (!status.ok()) return status;
    }
    return ByteSpan(buffer_).subspan(at - start_, count);
  }

 private:
  static constexpr uint64_t kPiece = uint64_t{1} << 20;
  const Log& log_;
  Bytes buffer_;
  uint64_t start_ = 0;
  uint64_t used_ = 0;
};

class Reading {
 public:
  Reading(Fs& fs, const std::string& folder, const Identity& identity, uint64_t safe_group,
          const std::function<Status(const GroupHeader&, ByteSpan)>& apply)
      : fs_(fs), folder_(folder), identity_(identity), safe_group_(safe_group), apply_(apply) {}

  Result<LogReport> run(uint64_t oldest_number, uint64_t first_group) {
    report_.next_group = first_group;
    VW_ASSIGN(const std::vector<uint64_t> numbers, live_logs(oldest_number));
    if (numbers.empty() || numbers.front() != oldest_number) {
      return damaged("the oldest live log " + log_name(oldest_number) + " is missing in " + folder_);
    }
    report_.last_number = numbers.back();
    for (const uint64_t number : numbers) {
      VW_ASSIGN(Log log, open(number));
      if (number != oldest_number && is_old_header(log)) {
        if (torn_) report_.dropped_bytes += log.size;
      } else if (log.has_header()) {
        report_.last_epoch = std::max(report_.last_epoch, log.epoch());
        VW_TRY(number == oldest_number ? read_oldest(log) : read_next(log));
        if (!torn_) last_ = std::move(log);
      } else {
        VW_TRY(check_broken(log, number == oldest_number));
      }
    }
    // The logs can also simply end too early.
    if (!torn_) VW_TRY(check_safe_group(place(last_.name, last_.end)));
    return report_;
  }

 private:
  using State = ParsedFileHeader::State;

  Result<std::vector<uint64_t>> live_logs(uint64_t oldest_number) {
    const auto names = fs_.list(folder_);
    if (!names.ok()) return Status(Code::kIoError, "list " + folder_ + ": " + names.status().message());
    std::vector<uint64_t> numbers;
    for (const std::string& name : names.value()) {
      const uint64_t number = log_number(name);
      if (number >= oldest_number) numbers.push_back(number);
    }
    std::ranges::sort(numbers);  // the names are in another order from 9 digits on
    return numbers;
  }

  Result<Log> open(uint64_t number) {
    Log log;
    log.number = number;
    log.name = log_name(number);
    auto file = fs_.open_read(join_path(folder_, log.name));
    if (!file.ok()) return Status(Code::kIoError, "open " + log.name + ": " + file.status().message());
    log.file = std::move(file).value();
    const auto size = log.file->size();
    if (!size.ok()) return Status(Code::kIoError, "size of " + log.name + ": " + size.status().message());
    log.size = size.value();
    Bytes block(std::min(log.size, kBlockSize));
    VW_TRY(read_fully(*log.file, log.name, 0, block));
    log.parsed = parse_file_header(block, identity_, number);
    VW_TRY(check_owner(log));
    return log;
  }

  // Rule 2, for complete headers. After a power cut, a new file can show the header of a removed
  // log, because its block belonged to that log. Groups enter a file only after its own header was
  // synced. So a file without any group can be such a new file, and a longer one was renamed or copied.
  static Status check_owner(const Log& log) {
    bool refuse = log.parsed.state == State::kRefused;
    if (log.parsed.state == State::kForeign && log.has_no_group()) {
      VW_PROBE("wal.header_of_a_removed_log");
      refuse = VW_PLANT("wal.header_of_a_removed_log_refused");
    } else if (log.parsed.state == State::kForeign) {
      refuse = !VW_PLANT("wal.renamed_log_ignored");
    }
    if (!refuse) return {};
    return damaged(log.name + " does not belong here: " + log.parsed.problem);
  }

  // The old header can have the right number too: a power cut took the name of a new file away, and
  // the next open used the number again. If the logs before it go further than its first group, it
  // is certainly old. If they do not, it is an empty log, or it has an older epoch and proves nothing.
  bool is_old_header(const Log& log) const {
    if (!log.has_header() || !log.has_no_group() || log.first_group() >= report_.next_group) return false;
    VW_PROBE("wal.old_header_with_the_same_number");
    return !VW_PLANT("wal.old_header_with_the_same_number_refused");
  }

  // Rule 2. A crash while a file is created leaves a bad header and no group. The manifest names
  // a log only after its header was synced, so for the oldest log no crash explains it.
  Status check_broken(const Log& log, bool oldest) {
    if (oldest) {
      return damaged("the header of the oldest live log " + log.name + " is damaged: " + log.parsed.problem +
                     ". It was complete when the manifest was written");
    }
    const auto refuse = [&](const FoundGroup& group) -> Status {
      if (VW_PLANT("wal.groups_behind_broken_header_ignored")) return {};
      return damaged("the header of " + log.name + " is damaged: " + log.parsed.problem + ". It was complete once, because " +
                     numbered(group.header.group) + " is in " + place(log.name, group.at));
    };
    VW_ASSIGN(const uint64_t used_end, scan_groups(*log.file, log.number, identity_, 0, log.size, refuse));
    if (torn_) report_.dropped_bytes += used_end;
    VW_PROBE("wal.broken_header_ignored");
    return {};
  }

  Status read_oldest(Log& log) {
    if (log.first_group() != report_.next_group) {
      return damaged(log.name + " starts with " + numbered(log.first_group()) + ", but the manifest says " +
                     numbered(report_.next_group));
    }
    return read_groups(log);
  }

  Status read_next(Log& log) {
    const uint64_t expected = report_.next_group;
    if (log.first_group() < expected) {
      return damaged(log.name + " starts with " + numbered(log.first_group()) +
                     ", but that number is already used in a log before it");
    }
    if (!torn_ && log.first_group() == expected) return read_groups(log);
    // Groups are missing between the last file and this one.
    if (!torn_) VW_TRY(begin_torn_end(last_));
    VW_TRY(check_header_proof(log));
    VW_ASSIGN(const uint64_t used_end, look_for_proof(log, kBlockSize));
    report_.dropped_bytes += used_end;
    return {};
  }

  // Phase one: groups in order.
  Status read_groups(Log& log) {
    Window window(log);
    while (log.end < log.size) {
      const Result<bool> good = read_one(log, window);
      if (good.status().code() == Code::kIoError && VW_PLANT("wal.read_error_is_the_end")) return {};
      if (!good.ok()) return good.status();
      if (good.value()) continue;
      VW_TRY(begin_torn_end(log));
      VW_ASSIGN(const uint64_t used_end, look_for_proof(log, log.end));
      report_.dropped_bytes += used_end - log.end;
      return {};
    }
    return {};
  }

  // Reads the group at log.end and moves behind it. False: the group is bad, and nothing changed.
  Result<bool> read_one(Log& log, Window& window) {
    const uint64_t available = log.size - log.end;
    VW_ASSIGN(const ByteSpan block, window.get(log.end, std::min(available, kBlockSize)));
    const auto group = parse_group_header(block, available);
    if (!group.has_value()) return false;
    const GroupHeader& header = group->header;
    const uint64_t bytes = kGroupHeaderSize + group->length;
    VW_ASSIGN(const ByteSpan stored, window.get(log.end, bytes));
    const uint32_t start = checksum_start(identity_, {log.number, log.end});
    if (crc32c(stored.subspan(kGroupChecksumFrom), start) != group->checksum) return false;
    if (!epoch_fits(header, log)) return false;
    if (header.group > report_.next_group) {
      // A torn write cannot look like this: nothing with a higher number was ever at this place.
      return damaged(place(log.name, log.end) + " holds " + numbered(header.group) + ", expected " +
                     numbered(report_.next_group) + ". The groups between them are missing");
    }
    if (header.group < report_.next_group) return false;
    VW_TRY(apply_(header, stored.subspan(kGroupHeaderSize)));
    ++report_.next_group;
    ++report_.groups;
    log.end += round_up_to_block(bytes);
    return true;
  }

  // Rule 3: the reference is the header of the same file, never the manifest.
  static bool epoch_fits(const GroupHeader& header, const Log& log) {
    return header.epoch == log.epoch() || VW_PLANT("wal.group_epoch_not_compared");
  }

  // Phase two: B is the group report_.next_group, and its place is the end of `log`.
  Status begin_torn_end(Log& log) {
    VW_PROBE("wal.torn_end");
    torn_ = true;
    torn_epoch_ = log.epoch();
    report_.dropped_file = log.name;
    report_.dropped_at = log.end;
    return check_safe_group(torn_place());
  }

  Status refuse_because(const std::string& proof) const { return was_safe(torn_place(), proof); }
  Status was_safe(const std::string& where, const std::string& proof) const {
    return damaged(numbered(report_.next_group) + " is damaged or missing in " + where + ", and it was safe once: " + proof);
  }
  std::string torn_place() const { return place(report_.dropped_file, report_.dropped_at); }

  Status check_safe_group(const std::string& where) const {
    if (safe_group_ < report_.next_group || VW_PLANT("wal.safe_group_ignored")) return {};
    VW_PROBE("wal.refused_by_manifest");
    return was_safe(where, "the manifest says that every group up to " + std::to_string(safe_group_) + " was synced");
  }

  // A header with a newer epoch proves nothing. An open that did not finish has written it.
  Status check_header_proof(const Log& log) const {
    const uint64_t first = log.first_group();
    const bool same_epoch = log.epoch() == torn_epoch_;
    if (first > report_.next_group && (same_epoch || VW_PLANT("wal.header_of_another_epoch_is_proof"))) {
      VW_PROBE("wal.refused_by_header");
      return refuse_because("the header of " + log.name + " says that every group before " + std::to_string(first) +
                            " was synced");
    }
    if (first == report_.next_group && same_epoch) {
      return damaged(torn_place() + " has damaged bytes after the last group. " +
                     log.name + " starts with " + numbered(first) + ", so the file before it was complete");
    }
    return {};
  }

  Result<uint64_t> look_for_proof(const Log& log, uint64_t from) const {
    if (VW_PLANT("wal.no_search_for_proofs")) return from;
    const auto check = [&](const FoundGroup& group) -> Status {
      if (!epoch_fits(group.header, log) || group.header.durable_group < report_.next_group) return {};
      VW_PROBE("wal.refused_by_group");
      return refuse_because(numbered(group.header.group) + " in " + place(log.name, group.at) +
                            " was written when every group up to " + std::to_string(group.header.durable_group) +
                            " was synced");
    };
    return scan_groups(*log.file, log.number, identity_, from, log.size, check);
  }

  Fs& fs_;
  const std::string& folder_;
  const Identity& identity_;
  const uint64_t safe_group_;
  const std::function<Status(const GroupHeader&, ByteSpan)>& apply_;
  LogReport report_;
  Log last_;                 // the last file whose groups were read in order
  bool torn_ = false;        // phase two
  uint64_t torn_epoch_ = 0;  // epoch of the file of B
};

}  // namespace

Result<LogReport> read_logs(Fs& fs, const std::string& folder, const Identity& identity, uint64_t oldest_number,
                            uint64_t first_group, uint64_t safe_group,
                            const std::function<Status(const GroupHeader&, ByteSpan payload)>& apply) {
  if (oldest_number == 0) return invalid("there is no log with number 0. A database without a log has nothing to read");
  if (first_group == 0) return invalid("group numbers start at 1");
  return Reading(fs, folder, identity, safe_group, apply).run(oldest_number, first_group);
}

}  // namespace vw::wal
