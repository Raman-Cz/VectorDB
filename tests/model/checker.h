// Runs a workload against vw::Database and stops at the first broken promise.
// The rules are docs/API.md, and docs/DESIGN.md section 16 ("After every crash, the checker
// requires"). Where the documents leave a case open, the checker follows the proposals in
// docs/reviews/open-questions-checker.md.
//
// What counts as confirmed:
// - Against a power cut: a `disk` write that returned ok, and everything before a later successful
//   `disk` write, log sync, seal, flush, publish or close, or up to stats().durable_seq.
// - Against a killed process: every write that returned ok, unless a sync has failed since.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "model/workload.h"

namespace vw::model {

// How often each fault and each interesting situation occurred. A zero is a hole in the test.
class Counters {
 public:
  void add(const std::string& name, uint64_t count = 1) { values_[name] += count; }
  void add_all(const Counters& other) {
    for (const auto& [name, count] : other.values_) values_[name] += count;
  }
  uint64_t of(const std::string& name) const {
    const auto it = values_.find(name);
    return it == values_.end() ? 0 : it->second;
  }
  const std::map<std::string, uint64_t>& all() const { return values_; }

 private:
  std::map<std::string, uint64_t> values_;
};
// Every situation that a long run must reach.
const std::vector<std::string>& expected_situations();
// One line for each counter. Expected ones with a zero are marked.
std::string table_of(const Counters& counters);

// Everything that decides a run. Equal configurations give equal runs.
struct RunConfig {
  uint64_t seed = 1;
  Shape shape = Shape::kPlain;
  uint64_t disk_seed = 0;           // chance on the disk
  uint64_t crash_at = 0;            // the disk stops at this operation; 0: only faults of the workload
  uint64_t crash_again_at = 0;      // and at this operation of the reopen; 0: chance decides
  Fault crash = Fault::kPowerCut;   // or kKill
  bool threads = false;             // the engine works with its own threads; runs do not repeat then
  std::vector<uint32_t> keep = {};  // only these entries of the workload; empty: all
};
// The command that repeats a run. Each program sets the path of the runner that it belongs to.
inline std::string runner_path = "crash_runner";
std::string command_of(const RunConfig& config);

struct RunResult {
  bool ok = true;
  bool crashed = false;       // crash_at was reached
  std::string report;         // for a failure: rule, difference, last requests, last disk operations
  uint64_t operations = 0;    // of the disk
  std::vector<std::string> trace;  // every disk operation and every answer
  Counters counters;
};

RunResult run(const RunConfig& config);
// The same with a given workload; `config` only decides the faults and the disk.
RunResult run(const RunConfig& config, const Workload& workload);

// Runs it twice. "" if both runs did the same disk operations and gave the same answers.
std::string difference_between_runs(const RunConfig& config);

// Leaves out entries while the run still fails. Returns the shortest failing configuration that
// it found within the time limit, and its result.
struct Shrunk {
  RunConfig config;
  RunResult result;
};
Shrunk shrink(const RunConfig& config, double seconds);

// The complete text for a failed run: the report, the short version, and the commands.
std::string explain(const RunConfig& config, const RunResult& result, double seconds_to_shrink = 20);

}  // namespace vw::model
