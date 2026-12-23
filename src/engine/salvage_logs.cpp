// Which groups of the logs count for a salvage, and what is lost between them.
#include <algorithm>
#include <utility>

#include "base/plant.h"
#include "engine/salvage_source.h"
#include "wal/layout.h"

namespace vw {
namespace {

using wal::FoundGroup;
using wal::LogRemains;

// Walks over all groups in the order of time and reports each place where some are missing.
class GapReport {
 public:
  GapReport(const store::Manifest* manifest, Problems& problems) : problems_(problems) {
    if (manifest == nullptr) return;
    has_manifest_ = true;
    flushed_seq_ = manifest->flushed_seq;
    last_seq_ = flushed_seq_;
    durable_group_ = manifest->durable_group;
    if (manifest->oldest_log == 0) return;
    next_group_ = manifest->first_group;
    next_seq_ = flushed_seq_ + 1;
  }

  // `next` is the log after this one, or null.
  void take(const LogRemains& log, const LogRemains* next) {
    file_ = wal::log_name(log.number);
    if (!log.has_header && log.groups.empty() && !VW_PLANT("engine.cut_log_loses_nothing")) {
      problems_.add(file_, cannot_be_read());
      problems_.newer_data_can_be_missing();
      rest_reported_ = next == nullptr;
    } else if (!log.has_header) {
      problems_.add(file_, "bytes 0 to 4095 (the header) are damaged. Nothing is lost by that");
    } else {
      if (next_group_.has_value() && log.first_group > *next_group_) {
        const bool first_is_there = !log.groups.empty() && log.groups.front().header.group == log.first_group;
        lose(groups_until(log.first_group) + " are missing before this file", first_is_there ? &log.groups.front() : nullptr);
        next_seq_.reset();
      }
      // A power cut can leave an old header in a new and empty log. Its number is too low.
      if (!log.groups.empty() || !next_group_.has_value()) next_group_ = log.first_group;
    }
    uint64_t at = kBlockSize;
    for (const FoundGroup& group : log.groups) {
      const uint64_t number = group.header.group;
      const bool gap = group.at > at || (next_group_.has_value() && number > *next_group_);
      if (!gap && next_seq_.has_value() && group.header.first_seq != *next_seq_) {
        problems_.add(file_, "the group at byte " + std::to_string(at) + " starts with request " + std::to_string(group.header.first_seq) +
                                 ", expected " + std::to_string(*next_seq_));
        problems_.newer_data_can_be_missing();
      }
      if (group.at > at) lose(bytes_from(at, group.at) + " are damaged", &group);
      else if (next_group_.has_value() && number > *next_group_) lose(groups_until(number) + " are missing before byte " + std::to_string(at), &group);
      at = wal::round_up_to_block(group.at + group.bytes);
      next_group_ = group.header.group + 1;
      next_seq_ = group.header.first_seq + group.header.count;
      last_seq_ = std::max(last_seq_, *next_seq_ - 1);
    }
    // A seal. Only a close names its seal in the manifest, and a seal after a pause proves nothing.
    clean_end_ = !log.groups.empty() && log.groups.back().header.count == 0 &&
                 (!has_manifest_ || log.groups.back().header.group == durable_group_ || VW_PLANT("engine.salvage_trusts_every_seal"));
    // The next log says with which group it starts. If that is the next one, an open has seen the
    // rest of this file and dropped it: no call for it had returned ok.
    const bool rest_was_dropped = next != nullptr && next->has_header && next_group_ == next->first_group &&
                                  !VW_PLANT("engine.dropped_rest_is_a_problem");
    if (log.too_long) problems_.add(file_, "the file is longer than a log can be. The bytes from " + std::to_string(wal::kMaxLogSize) + " on were not read");
    if (log.used > at && !rest_was_dropped) report_rest(at, log.used, next == nullptr);
  }

  // After the last log. `unused` are the newer ones that look as if a crash had stopped their
  // creation. An open ignores them, but a log that was cut in its header looks the same.
  void finish(const std::vector<std::string>& unused, bool last_was_read) {
    for (const std::string& file : unused) problems_.note(file, cannot_be_read());
    if (rest_reported_) return;
    if (next_group_.has_value() && *next_group_ <= durable_group_) {
      return lose("the log ends before the group " + std::to_string(durable_group_) + ", which was safe on the disk", nullptr);
    }
    if (last_was_read && !clean_end_ && !VW_PLANT("engine.salvage_ignores_open_end")) problems_.note(file_, no_clean_end(last_seq_));
  }

  void file_is_lost(const std::string& file, const std::string& why) {
    file_ = file;
    lose(why, nullptr);
    next_group_.reset();
    next_seq_.reset();
  }

 private:
  std::string cannot_be_read() const {
    const std::string lost = last_seq_ == 0 ? "All its requests" : "Requests after seq " + std::to_string(last_seq_);
    return "this log cannot be read. " + lost + " are lost if it had any";
  }

  std::string groups_until(uint64_t end) const {
    return "the groups " + std::to_string(*next_group_) + " to " + std::to_string(end - 1);
  }

  // `next` is the first group after the lost part, if it is there.
  void lose(const std::string& what, const FoundGroup* next) {
    if (next != nullptr && next->header.first_seq <= flushed_seq_ + 1) {
      problems_.add(file_, what + ". Nothing is lost by that: the segments hold these requests");
      return;
    }
    std::string lost = "requests, and nobody can tell how many";
    if (next != nullptr && next_seq_.has_value() && next->header.first_seq >= *next_seq_) {
      lost = count_of(next->header.first_seq - *next_seq_, "request");  // 0: only a seal
    }
    problems_.add(file_, what + ". Lost: " + lost);
    if (!VW_PLANT("engine.lost_requests_not_said")) problems_.newer_data_can_be_missing();
  }

  void report_rest(uint64_t at, uint64_t end, bool is_last) {
    rest_reported_ = is_last;
    const bool was_safe = next_group_.has_value() && *next_group_ <= durable_group_;
    if (!is_last || was_safe) return lose(bytes_from(at, end) + " are damaged", nullptr);
    problems_.add(file_, bytes_from(at, end) + " hold no whole group. Either a crash has cut a write that was not confirmed, "
                                               "or the last requests are damaged and lost");
    if (!VW_PLANT("engine.cut_end_without_warning")) problems_.newer_data_can_be_missing();
  }

  Problems& problems_;
  std::string file_ = "MANIFEST";
  uint64_t flushed_seq_ = 0;
  uint64_t durable_group_ = 0;
  uint64_t last_seq_ = 0;  // the highest one that was found
  std::optional<uint64_t> next_group_;
  std::optional<uint64_t> next_seq_;
  bool rest_reported_ = false;  // of the last log
  bool clean_end_ = false;      // of the last log
  bool has_manifest_ = false;
};

// A group enters a log only after its header was synced. So a crash can leave a wrong header only in a
// file that never held a group, and an open ignores this file. A header that this program cannot read
// is another case: the open refuses it.
bool was_never_used(Fs& fs, const std::string& path, const LogSource& log) {
  const auto file = fs.open_read(path);
  const auto size = file.ok() ? file.value()->size() : Result<uint64_t>(file.status());
  if (!size.ok() || size.value() > kBlockSize || !log.identity.has_value()) return false;
  Bytes block(size.value());
  if (!read_exact(*file.value(), 0, block).ok()) return false;
  return wal::parse_file_header(block, *log.identity, log.number).state == wal::ParsedFileHeader::State::kWrong;
}

Result<LogRemains> read_log(Fs& fs, const std::string& path, const LogSource& log) {
  VW_ASSIGN(const auto file, fs.open_read(path));
  if (log.identity.has_value()) return wal::find_remains(*file, log.number, *log.identity);
  VW_ASSIGN(const uint64_t blocks, wal::count_possible_groups(*file));
  return damaged("the secret of the database is lost, with the manifest and the headers of all logs. " + count_of(blocks, "block") +
                 " can be the start of a group, but nobody can prove it");
}

}  // namespace

std::vector<GroupSource> find_groups(Fs& fs, const std::string& folder, std::vector<LogSource> logs,
                                     const store::Manifest* manifest, Problems& problems) {
  std::ranges::sort(logs, {}, &LogSource::number);
  GapReport gaps(manifest, problems);
  if (manifest != nullptr) {
    // Older logs are done: their requests are in the segments, and only their delete is missing.
    std::erase_if(logs, [&](const LogSource& log) { return log.number < manifest->oldest_log; });
    const bool is_there = !logs.empty() && logs.front().number == manifest->oldest_log;
    if (manifest->oldest_log != 0 && !is_there) gaps.file_is_lost(wal::log_name(manifest->oldest_log), "the file is missing");
  }
  std::vector<LogRemains> remains;
  std::vector<std::string> unused;
  for (const LogSource& log : logs) {
    const std::string name = wal::log_name(log.number);
    if (manifest != nullptr && log.number != manifest->oldest_log && was_never_used(fs, join_path(folder, name), log)) {
      if (!VW_PLANT("engine.unused_log_not_noted")) unused.push_back(name);
      continue;
    }
    auto found = read_log(fs, join_path(folder, name), log);
    if (found.ok()) remains.push_back(std::move(found).value());
    else gaps.file_is_lost(name, reason_of(found.status(), name));
  }
  wal::remove_dropped_groups(remains);

  std::vector<GroupSource> groups;
  const uint64_t flushed_seq = manifest == nullptr ? 0 : manifest->flushed_seq;
  for (size_t i = 0; i < remains.size(); ++i) {
    gaps.take(remains[i], i + 1 < remains.size() ? &remains[i + 1] : nullptr);
    for (const FoundGroup& group : remains[i].groups) {
      const GroupSource source{remains[i].number, group};
      if (group.header.count > 0 && source.last_seq() > flushed_seq) groups.push_back(source);
    }
  }
  gaps.finish(unused, !remains.empty() && remains.back().number == logs.back().number);
  return groups;
}

std::vector<Request> read_group_requests(Fs& fs, const std::string& folder, const wal::Identity& identity,
                                         const GroupSource& source, Problems& problems) {
  const std::string name = wal::log_name(source.log);
  const auto read = [&]() -> Result<std::vector<Request>> {
    VW_ASSIGN(const auto file, fs.open_read(join_path(folder, name)));
    VW_ASSIGN(const Bytes payload, wal::read_group(*file, source.log, identity, source.group));
    return read_requests(payload, source.group.header.count);
  };
  auto requests = read();
  if (requests.ok()) return std::move(requests).value();
  problems.add(name, "the group at byte " + std::to_string(source.group.at) + " cannot be used: " + reason_of(requests.status(), name) +
                         ". Lost: " + count_of(source.group.header.count, "request"));
  problems.newer_data_can_be_missing();
  return {};
}

}  // namespace vw
