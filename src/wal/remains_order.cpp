// Which of the groups with a right checksum belong to the log. The rules are at choose_groups().
#include <algorithm>
#include <utility>

#include "base/plant.h"
#include "wal/layout.h"
#include "wal/remains.h"

namespace vw::wal {
namespace {

// What must come next, and where. A value that nobody knows is empty.
struct Edge {
  uint64_t at = kBlockSize;     // position in the current file
  uint64_t damaged_blocks = 0;  // at the end of the files before this one
  std::optional<uint64_t> group;
  std::optional<uint64_t> seq;
  bool seq_is_exact = false;    // otherwise the seq is this one or a higher one
  std::optional<uint64_t> epoch;  // of the current file
};

Edge after(const FoundGroup& group) {
  return {round_up_to_block(group.at + group.bytes), 0, group.header.group + 1, group.header.first_seq + group.header.count, true,
          group.header.epoch};
}

// Can `next` be the first group behind the edge that is not lost?
bool fits(const Edge& edge, const FoundGroup& next) {
  const uint64_t blocks = edge.damaged_blocks + (next.at - edge.at) / kBlockSize;
  const GroupHeader& header = next.header;
  if (edge.epoch.has_value() && header.epoch != *edge.epoch && !VW_PLANT("wal.two_epochs_in_a_file")) return false;
  if (!edge.group.has_value()) return blocks == 0;
  if (header.group < *edge.group) return false;
  const uint64_t missing = header.group - *edge.group;
  if (blocks == 0 && missing != 0) return false;
  if (blocks > 0 && missing == 0 && !VW_PLANT("wal.gap_without_lost_group_accepted")) return false;
  if (missing > blocks && !VW_PLANT("wal.gap_too_small_accepted")) return false;
  if (!edge.seq.has_value() || VW_PLANT("wal.wrong_seq_salvaged")) return true;
  if (header.first_seq < *edge.seq) return false;
  // Each request takes at least one byte.
  return !edge.seq_is_exact || header.first_seq - *edge.seq <= blocks * kBlockSize;
}

// More damaged parts than this in one file: the time would grow with their square.
constexpr size_t kMaxRuns = 1000;

using Run = std::vector<FoundGroup>;  // each group follows the one before it directly

std::vector<Run> split_into_runs(const std::vector<FoundGroup>& groups) {
  std::vector<Run> runs;
  for (const FoundGroup& group : groups) {
    const bool follows = !runs.empty() && group.at == after(runs.back().back()).at && fits(after(runs.back().back()), group);
    if (!follows) runs.emplace_back();
    runs.back().push_back(group);
  }
  return runs;
}

// Finds the longest chain of runs in which each run continues the one before it. The groups that are
// really from the log always make a chain. A copy inside of a destroyed group can only replace them,
// and the numbers then cost at least one real group behind it.
class Chain {
 public:
  Chain(std::vector<Run> runs, const Edge& start) : runs_(std::move(runs)), links_(runs_.size()) {
    for (size_t i = 0; i < runs_.size(); ++i) {
      connect(i, start, kStart, 0);
      for (size_t before = 0; before < i; ++before) {
        if (links_[before].length > 0) connect(i, after(runs_[before].back()), before, links_[before].length);
      }
    }
  }

  // Moves the groups into the log, and the others to the groups that are left out. Returns the last
  // run of the chain, or nothing.
  std::optional<FoundGroup> store(LogRemains& log) {
    size_t last = kStart;
    for (size_t i = 0; i < runs_.size(); ++i) {
      if (links_[i].length > 0 && (last == kStart || is_better(links_[i].length, links_[last].length))) last = i;
    }
    std::vector<size_t> kept_from(runs_.size(), ~size_t{0});
    for (size_t i = last; i != kStart; i = links_[i].before) kept_from[i] = links_[i].skipped;
    for (size_t i = 0; i < runs_.size(); ++i) {
      for (size_t k = 0; k < runs_[i].size(); ++k) {
        if (k >= kept_from[i]) log.groups.push_back(runs_[i][k]);
        else log.left_out.push_back({runs_[i][k], "its numbers do not continue the groups around it"});
      }
    }
    return last == kStart ? std::nullopt : std::optional(runs_[last].back());
  }

 private:
  static constexpr size_t kStart = ~size_t{0};
  struct Link {
    size_t length = 0;   // groups in the best chain that ends with this run; 0: there is none
    size_t before = kStart;
    size_t skipped = 0;  // groups at the start of this run that are not in the chain
  };

  // If two chains have the same length, the later one counts: the real groups come after the damage.
  static bool is_better(size_t length, size_t best) {
    if (VW_PLANT("wal.first_run_wins")) return best == 0;
    return length >= best;
  }

  // A copy at the very end of a destroyed group stands directly before the next real group. So the
  // start of a run can be wrong and its rest right.
  void connect(size_t i, const Edge& edge, size_t before, size_t length) {
    const auto first = std::ranges::find_if(runs_[i], [&](const FoundGroup& group) { return fits(edge, group); });
    if (first == runs_[i].end()) return;
    length += static_cast<size_t>(runs_[i].end() - first);
    if (is_better(length, links_[i].length)) links_[i] = {length, before, static_cast<size_t>(first - runs_[i].begin())};
  }

  const std::vector<Run> runs_;
  std::vector<Link> links_;
};

// Returns what must come after this file.
Edge choose_in_file(LogRemains& log, const Edge& start) {
  std::vector<Run> runs = split_into_runs(std::exchange(log.groups, {}));
  for (; runs.size() > kMaxRuns; runs.pop_back()) {
    for (const FoundGroup& group : runs.back()) log.left_out.push_back({group, "this file has too many damaged parts"});
  }
  const auto last = Chain(std::move(runs), start).store(log);
  return last.has_value() ? after(*last) : start;
}

Edge start_of(const LogRemains& log, const Edge& before) {
  Edge edge = before;
  edge.at = kBlockSize;
  edge.epoch.reset();
  if (!log.has_header) return edge;
  edge.epoch = log.epoch;
  // The header is not data of a client, so its number counts. If groups are missing before it, the
  // seq can only be higher.
  edge.seq_is_exact = before.seq_is_exact && before.group == log.first_group;
  edge.group = log.first_group;
  edge.damaged_blocks = 0;
  return edge;
}

// An open drops a torn end, and then it gives the numbers of the dropped groups to new ones.
void leave_out_dropped(std::vector<LogRemains>& logs) {
  uint64_t limit = ~uint64_t{0};
  for (auto log = logs.rbegin(); log != logs.rend(); ++log) {
    const auto dropped = std::ranges::stable_partition(log->groups, [&](const FoundGroup& group) { return group.header.group < limit; });
    for (const FoundGroup& group : dropped) log->left_out.push_back({group, "an open after a crash had dropped it"});
    log->groups.erase(dropped.begin(), dropped.end());
    if (log->has_header) limit = std::min(limit, log->first_group);
  }
}

}  // namespace

void choose_groups(std::vector<LogRemains>& logs, bool knows_secret) {
  if (!VW_PLANT("wal.dropped_groups_salvaged")) leave_out_dropped(logs);
  if (knows_secret) return;
  Edge edge;
  for (LogRemains& log : logs) {
    edge = choose_in_file(log, start_of(log, edge));
    const uint64_t used = round_up_to_block(log.used);
    if (used > edge.at) edge.damaged_blocks += (used - edge.at) / kBlockSize;
  }
}

}  // namespace vw::wal
