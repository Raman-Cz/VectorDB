// One run of a workload. Used by checker.cpp only.
// The functions are spread over runner.cpp (requests), recovery.cpp (crashes and damage) and
// purge_check.cpp (deleted bytes, backups).
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "engine/database.h"
#include "model/checker.h"
#include "model/compare.h"
#include "model/model.h"
#include "model/watch_fs.h"
#include "model/watchdog.h"

namespace vw::model {

struct Mismatch {
  std::string text;
};

inline const std::string kFolder = "db";

std::string text_of(const Codes& codes);  // "not_found or invalid_argument"

// The states that the database went through since the last open.
struct Point {
  Model state;
  size_t proof = 0;                // every point up to this one was safe when this one was logged
  std::vector<std::string> died;   // rare marks that this request removed
};

// Ends a run early although nothing is wrong.
struct Finished {};

class Runner {
 public:
  Runner(const RunConfig& config, const Workload& workload);
  ~Runner();
  RunResult run();

 private:
  [[noreturn]] void fail(const std::string& text) const { throw Mismatch{text}; }
  void require(bool good, const std::string& text) const {
    if (!good) fail(text);
  }
  void require_same(const std::string& difference, const std::string& what) const {
    if (!difference.empty()) fail(what + ": " + difference);
  }
  // Runs reads that must be right. A thread of the engine can reach the planned crash meanwhile. Then
  // the disk gives nothing more, no answer counts, and the next call finds the stopped disk.
  template <typename Reads>
  void must_be_right(const Reads& reads) const {
    try {
      reads();
    } catch (const Mismatch&) {
      if (!config_.threads || !disk_.stopped()) throw;
    }
  }
  void note(const std::string& line) { answers_.push_back(line); }

  // --- judge.cpp ---
  struct Trouble {
    bool read = false;    // a read failed
    bool change = false;  // something that changes the disk failed
    bool riddle = false;  // and nobody can know if it happened
    bool copy = false;    // it was in the folder of a backup
  };
  Trouble trouble_in_this_call() const;
  bool troubled() const;  // a fault can excuse an error now
  void judge_error(const Status& status, const Codes& legal, const std::string& what);
  void check_events();
  void check_stats();
  void after_call();

  // --- runner.cpp ---
  void execute(const Op& op);
  void finish();
  void write(const Op& op);
  void judge_write(const Op& op, const WriteAnswer& want, Model next, const Result<WriteResult>& got);
  void read(const Op& op);
  void work(const Op& op);
  bool drain(Dice& dice);
  bool one_step(Step step);
  void add_point(Model next, bool changed);
  void confirm_all() { disk_safe_ = proven_ = points_.size() - 1; }
  const Model& now() const { return points_.back().state; }
  bool failed_in_this_call() const { return fs_.failed_since(call_start_); }

  // --- recovery.cpp ---
  struct Down {
    bool clean = false;
    bool power = false;
  };
  Down shut_down(Dice& dice);  // closes or crashes, and leaves the database closed
  void cut(bool power);
  void reopen(Dice& dice);
  void crash(Fault how, Dice& dice);
  void open_through_faults(bool power, Dice& dice);
  void settle(size_t floor, bool damaged, const std::string& what);
  Dump read_state(Database& database, bool damaged);
  void judge_new_folder(size_t first_event);
  void verify_answers(bool damaged);
  void one_unreadable_file(Dice& dice);
  void read_with_unreadable_file(Dice& dice);
  void damage_files(Dice& dice);
  void salvage_damaged();
  std::vector<std::string> data_files() const;
  // The oldest state that a reopen may show after a crash, and after damaged bytes.
  size_t crash_floor(bool power) const { return power || sync_failed_ ? disk_safe_ : points_.size() - 1; }
  size_t damage_floor(bool power) const;

  // --- purge_check.cpp ---
  std::set<std::string> marks_of(const Row& row, const CollectionSpec& spec) const;
  std::vector<std::string> died_between(const Model& before, const Model& after) const;
  void remember_versions(const Model& before, const Model& after);
  void check_purged(uint64_t up_to_seq, const std::string& why);
  void count_live_marks();
  void backup();
  std::map<std::string, Bytes> files_in(const std::string& folder) const;

  const RunConfig& config_;
  const Workload& work_;
  SimFs disk_;
  WatchFs fs_;
  TestClock clock_;
  SimRandom random_;
  Env env_;
  Options options_;
  std::shared_ptr<Database> db_;
  Counters counters_;
  std::vector<std::string> answers_;

  std::vector<Point> points_;
  std::optional<Model> unknown_;  // the state if the request with outcome_unknown happened
  size_t disk_safe_ = 0;          // this point survives a power cut
  size_t proven_ = 0;             // damage up to this point is always noticed
  std::map<std::string, uint64_t> dead_marks_;  // rare bytes -> seq of the request that removed them
  std::vector<std::pair<CollectionSpec, RowPtr>> versions_;  // every row that was ever stored

  uint64_t session_ = 0;       // goes up at each open
  uint64_t last_epoch_ = 0;
  uint64_t purged_seq_ = 0;
  size_t events_seen_ = 0;
  size_t call_start_ = 0;      // the first disk event of the current call
  bool must_be_read_only_ = false;
  bool may_be_read_only_ = false;
  bool answered_unknown_ = false;  // the current call answered outcome_unknown
  bool read_only_ = false;     // what the engine says
  bool sync_failed_ = false;
  bool was_full_ = false;      // since the last open or the last kFreeDisk
  uint64_t backups_ = 0;  // the number in the name of the next folder. A random name can come twice
  bool no_new_file_ = false;   // a create failed, and no flush has worked since then
  uint64_t flushed_seq_ = 0;   // what stats() said last
  bool disturbed_ = false;     // something failed since the last open or the last start of background work
  std::set<std::string> broken_logs_;  // their header was never complete
  bool folder_at_risk_ = false;  // its name is not safe, and no later open can see it
  bool folder_lost_ = false;     // and then the power failed
  uint64_t turned_back_ms_ = 0;        // all jumps of the wall clock into the past, together
  int calls_while_read_only_ = 0;
  Fault crash_kind_ = Fault::kPowerCut;
  bool crashed_ = false;       // config_.crash_at was reached
  bool ended_ = false;
  size_t open_start_ = 0;     // the first disk event of the last open
  size_t session_start_ = 0;  // the first disk event after the last open
  std::optional<Watchdog> watchdog_;  // with threads
};

}  // namespace vw::model
