// Runs one configuration, makes the report, and shrinks a failing workload.
#include "model/checker.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <numeric>

#include "model/runner.h"

namespace vw::model {
namespace {

// A report has at most 60 lines.
constexpr size_t kLinesOfDifference = 6;
constexpr size_t kLastRequests = 24;
constexpr size_t kLastOperations = 14;
constexpr size_t kLineBytes = 240;

const char* shape_name(Shape shape) {
  switch (shape) {
    case Shape::kPlain: return "plain";
    case Shape::kShort: return "short";
    case Shape::kMixed: return "mixed";
    case Shape::kDamage: return "damage";
  }
  return "?";
}

std::string last_lines(const std::vector<std::string>& lines, size_t count) {
  std::string text;
  const size_t start = lines.size() > count ? lines.size() - count : 0;
  if (start > 0) text += "  ... " + std::to_string(start) + " earlier lines\n";
  for (size_t i = start; i < lines.size(); ++i) text += "  " + printable(lines[i], kLineBytes) + "\n";
  return text;
}

std::string first_lines(const std::string& text, size_t count) {
  std::string out;
  size_t at = 0;
  for (size_t line = 0; line < count && at < text.size(); ++line) {
    const size_t end = std::min(text.find('\n', at), text.size());
    out += printable(text.substr(at, end - at), kLineBytes) + "\n";
    at = end + 1;
  }
  return out;
}

double seconds_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

Workload keep_some(Workload work, const std::vector<uint32_t>& keep) {
  if (keep.empty()) return work;
  std::vector<Op> ops;
  for (const uint32_t index : keep) {
    if (index < work.ops.size()) ops.push_back(work.ops[index]);
  }
  work.ops = std::move(ops);
  return work;
}

// The start of the first line without its numbers. Two runs that break the same promise share it.
std::string promise_of(const RunResult& result) {
  std::string text = result.report.substr(0, result.report.find('\n'));
  std::erase_if(text, [](char c) { return c >= '0' && c <= '9'; });
  return text.substr(0, 48);
}

// Tries a shorter list. The numbers of the disk operations move when entries disappear, so a
// crash is tried at every operation again, and other chances on the disk are tried too.
std::optional<Shrunk> still_fails(RunConfig config, const Workload& all, const std::string& promise, double seconds_left) {
  const auto start = std::chrono::steady_clock::now();
  const Workload work = keep_some(all, config.keep);
  const uint64_t first_seed = config.disk_seed;
  for (uint64_t chance = 0; chance < 4; ++chance) {
    config.disk_seed = first_seed + chance;
    if (config.crash_at == 0) {
      RunResult result = run(config, work);
      if (!result.ok && promise_of(result) == promise) return Shrunk{config, std::move(result)};
    } else {
      for (config.crash_at = 1;; ++config.crash_at) {
        RunResult result = run(config, work);
        if (!result.ok && promise_of(result) == promise) return Shrunk{config, std::move(result)};
        if (!result.crashed) break;
        if (seconds_since(start) > seconds_left) return std::nullopt;
      }
    }
    if (seconds_since(start) > seconds_left) break;
  }
  return std::nullopt;
}

}  // namespace

const std::vector<std::string>& expected_situations() {
  static const std::vector<std::string> kNames = {
      "power cut", "process killed", "crash during an open", "three crashes in a row", "second recovery",
      "failed write", "failed create, rename, remove or lock", "failed sync", "write on a full disk", "open failed on a full disk", "open failed after a failed sync",
      "failed read", "open failed after a failed read", "several faults in one open", "wall clock moved",
      "a full disk refused to remove a file", "a full disk refused another change", "a change of a backup failed",
      "new folder removed after a failed sync of its parent", "write refused, two memtables wait", "a write without a change",
      "outcome_unknown", "unknown request survived", "unknown request vanished", "unconfirmed write lost",
      "read-only", "reopen of a read-only database", "write refused, disk almost full", "delete accepted, disk almost full",
      "write on disk", "write in the OS cache", "clean reopen", "torn end dropped", "requests replayed", "orphan files removed",
      "refusal: damage", "refusal: unreadable file", "reads with an unreadable file", "opened despite damage", "salvage", "salvaged rows", "salvaged a part of a row",
      "purge completed", "purge age passed", "purged vector looked for", "purged unit vector looked for", "purged text looked for", "purged word looked for",
      "purged id looked for", "living vector found in a file", "living unit vector found in a file", "living text found in a file",
      "living id found in a file", "backup compared", "backup cut off, copy refused",
      "exact search", "graph search", "hybrid search", "search stopped early"};
  return kNames;
}

std::string table_of(const Counters& counters) {
  std::map<std::string, uint64_t> all = counters.all();
  for (const std::string& name : expected_situations()) all.try_emplace(name, 0);
  std::string text;
  for (const auto& [name, count] : all) {
    std::string number = std::to_string(count);
    text += std::string(number.size() < 12 ? 12 - number.size() : 0, ' ') + number + "  " + name;
    text += count == 0 ? "   <- HOLE: this never happened\n" : "\n";
  }
  return text;
}

std::string command_of(const RunConfig& config) {
  std::string text;
  if (const char* plant = std::getenv("VW_PLANT")) text = std::string("VW_PLANT=") + plant + " ";
  text += runner_path + " --seed " + std::to_string(config.seed) + " --shape " + shape_name(config.shape);
  if (config.disk_seed != 0) text += " --disk-seed " + std::to_string(config.disk_seed);
  if (config.crash_at != 0) {
    text += std::string(" --crash ") + (config.crash == Fault::kKill ? "kill" : "power") + " --at " + std::to_string(config.crash_at);
  }
  if (config.crash_again_at != 0) text += " --again-at " + std::to_string(config.crash_again_at);
  if (config.threads) text += " --threads";
  for (size_t i = 0; i < config.keep.size(); ++i) text += (i == 0 ? " --keep " : ",") + std::to_string(config.keep[i]);
  return text;
}

RunResult Runner::run() {
  RunResult result;
  size_t done = 0;
  try {
    Dice dice(config_.seed ^ config_.disk_seed ^ 0xD15C);
    crash_kind_ = config_.crash;
    if (config_.threads) watchdog_.emplace(clock_, command_of(config_));
    if (config_.crash_at > 0) disk_.crash_at(config_.crash_at);
    open_through_faults(false, dice);
    for (const Op& op : work_.ops) {
      note("#" + std::to_string(done++) + " " + describe(op));
      execute(op);
      if (ended_) break;
    }
    if (!ended_) finish();
  } catch (const Finished&) {
    // Nothing is left that could be compared.
  } catch (const Mismatch& mismatch) {
    result.ok = false;
    std::vector<std::string> operations;
    for (const DiskEvent& event : fs_.events_since(0)) operations.push_back(describe(event));
    result.report = first_lines("BROKEN PROMISE: " + mismatch.text, kLinesOfDifference) + "seed " + std::to_string(config_.seed) + ", workload entry " +
                    std::to_string(done) + " of " + std::to_string(work_.ops.size()) + ", disk operation " +
                    std::to_string(disk_.operations());
    if (config_.crash_at > 0) {
      result.report += std::string(", ") + (config_.crash == Fault::kKill ? "process kill" : "power cut") +
                       " at disk operation " + std::to_string(config_.crash_at);
    }
    result.report += "\nLast requests and answers:\n" + last_lines(answers_, kLastRequests) + "Last disk operations:\n" +
                     last_lines(operations, kLastOperations);
  }
  result.crashed = crashed_;
  result.operations = disk_.operations();
  for (const DiskEvent& event : fs_.events_since(0)) result.trace.push_back(describe(event));
  result.trace.insert(result.trace.end(), answers_.begin(), answers_.end());
  result.counters = counters_;
  return result;
}

RunResult run(const RunConfig& config, const Workload& workload) { return Runner(config, workload).run(); }

RunResult run(const RunConfig& config) {
  return run(config, keep_some(make_workload(config.seed, config.shape), config.keep));
}

std::string difference_between_runs(const RunConfig& config) {
  const std::vector<std::string> first = run(config).trace;
  const std::vector<std::string> second = run(config).trace;
  if (first == second) return "";
  size_t at = 0;
  while (at < first.size() && at < second.size() && first[at] == second[at]) ++at;
  return "BROKEN PROMISE: two runs of one seed differ at line " + std::to_string(at) + ":\n  " +
         (at < first.size() ? first[at] : "the end") + "\n  " + (at < second.size() ? second[at] : "the end") +
         "\nRun it again alone:\n  " + command_of(config) + "\n";
}

Shrunk shrink(const RunConfig& config, double seconds) {
  const auto start = std::chrono::steady_clock::now();
  const Workload all = make_workload(config.seed, config.shape);
  Shrunk best{config, run(config)};
  if (best.config.keep.empty()) {
    best.config.keep.resize(all.ops.size());
    std::iota(best.config.keep.begin(), best.config.keep.end(), 0U);
  }
  if (best.result.ok || config.threads) return best;
  const std::string promise = promise_of(best.result);
  for (size_t part = std::max<size_t>(1, best.config.keep.size() / 2); part > 0; part /= 2) {
    // From the back: the entries behind the failure go first.
    for (size_t end = best.config.keep.size(); end > 0;) {
      const double left = seconds - seconds_since(start);
      if (left <= 0) return best;
      const size_t begin = end > part ? end - part : 0;
      RunConfig shorter = best.config;
      shorter.keep.erase(shorter.keep.begin() + static_cast<std::ptrdiff_t>(begin),
                         shorter.keep.begin() + static_cast<std::ptrdiff_t>(std::min(end, shorter.keep.size())));
      if (!shorter.keep.empty()) {
        if (std::optional<Shrunk> found = still_fails(shorter, all, promise, left)) best = std::move(*found);
      }
      end = begin;
    }
  }
  return best;
}

std::string explain(const RunConfig& config, const RunResult& result, double seconds_to_shrink) {
  const std::string again = "Run it again alone:\n  " + command_of(config) + "\n";
  if (seconds_to_shrink <= 0) return result.report + again;
  const Shrunk shrunk = shrink(config, seconds_to_shrink);
  if (shrunk.result.ok) return result.report + again + "The second run of the same configuration did not fail.\n";
  // The long run breaks the same promise, so its own report would only be longer.
  return shrunk.result.report + "This is the shortest workload that still fails, with " + std::to_string(shrunk.config.keep.size()) +
         " entries. Run it again alone:\n  " + command_of(shrunk.config) + "\nThe run that found it:\n  " + command_of(config) + "\n";
}

}  // namespace vw::model
