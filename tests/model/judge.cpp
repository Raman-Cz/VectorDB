// Decides which errors are right, and what a fault of the disk does to the database.
// The rules are docs/DESIGN.md section 4, "Failure" and "Full disk".
#include "model/runner.h"

namespace vw::model {

std::string text_of(const Codes& codes) {
  std::string text;
  for (const Code code : codes) text += std::string(text.empty() ? "" : " or ") + code_name(code);
  return text.empty() ? "ok" : text;
}

Runner::Trouble Runner::trouble_in_this_call() const {
  Trouble trouble;
  for (const DiskEvent& event : fs_.events_since(call_start_)) {
    if (event.result == Code::kOk) continue;
    const bool sync = event.verb == Verb::kSync || event.verb == Verb::kSyncFolder;
    const bool full = event.result == Code::kResourceExhausted;
    trouble.read = trouble.read || event.verb == Verb::kRead;
    trouble.change = trouble.change || event.verb != Verb::kRead;
    // A full disk is no riddle: the change did not happen. Only a part of a log write can stay.
    trouble.riddle = trouble.riddle || (event.verb != Verb::kRead && (sync || !full || event.path.ends_with(".wal")));
  }
  return trouble;
}

bool Runner::troubled() const {
  return disk_.stopped() || fs_.full() || was_full_ || work_.tight_memory || fs_.failed_since(call_start_);
}

// An error is right if the request deserves it, or if a fault of the disk explains it.
void Runner::judge_error(const Status& status, const Codes& legal, const std::string& what) {
  const Code code = status.code();
  if (legal.contains(code)) return;
  if (read_only_ && code == Code::kReadOnly) return;
  const Trouble trouble = trouble_in_this_call();
  if (disk_.stopped() || trouble.riddle || (trouble.change && config_.threads)) {
    if (code == Code::kOutcomeUnknown || code == Code::kReadOnly) return;
  }
  if ((disk_.stopped() || trouble.change || trouble.read) && code == Code::kIoError) return;
  if (trouble.read && code == Code::kDamaged) return;
  if (code == Code::kResourceExhausted) {
    if (disk_.stopped() || trouble.change || fs_.full() || was_full_ || work_.tight_memory) return;
    if (db_->stats().waiting_memtables >= 2) return;
  }
  fail(what + " answered " + status.to_string() + ", but it should answer " + text_of(legal));
}

// Which failures must stop the writes, and which must not.
void Runner::check_events() {
  const std::vector<DiskEvent> events = fs_.events_since(events_seen_);
  events_seen_ += events.size();
  bool must_stop_after_this_call = answered_unknown_;
  for (const DiskEvent& event : events) {
    const bool ours = event.path == kFolder || event.path.starts_with(kFolder + "/");
    if (event.verb == Verb::kRead) {  // "A write or sync of the disk failed" is the only reason to stop
      counters_.add("failed read");
      read_failed_ = true;
      continue;
    }
    if (must_be_read_only_ && ours && !config_.threads) {
      fail("the engine goes on after a failed sync or log write: " + describe(event));
    }
    if (event.result == Code::kOk || event.stopped) continue;
    const bool log = event.path.ends_with(".wal");
    const bool log_group = log && event.verb == Verb::kWrite && event.offset > 0;
    if (event.verb == Verb::kSync || event.verb == Verb::kSyncFolder) {
      counters_.add("failed sync");
      may_be_read_only_ = true;
      if (ours) must_be_read_only_ = sync_failed_ = true;
      continue;
    }
    if (log && event.verb == Verb::kWrite) broken_logs_.insert(event.path);
    if (event.result == Code::kResourceExhausted) {
      counters_.add(event.verb == Verb::kWrite    ? "write on a full disk"
                    : event.verb == Verb::kRemove ? "a full disk refused to remove a file"
                                                  : "a full disk refused another change");
      was_full_ = true;
    } else {
      counters_.add(event.verb == Verb::kWrite ? "failed write" : "failed create, rename, remove or lock");
      may_be_read_only_ = true;
    }
    if (log && event.verb == Verb::kRemove) {
      may_be_read_only_ = true;  // a log that was never complete could later hide confirmed groups
      must_stop_after_this_call = must_stop_after_this_call || broken_logs_.contains(event.path);
    }
    if (log_group && ours) may_be_read_only_ = must_be_read_only_ = true;
  }
  if (must_stop_after_this_call) may_be_read_only_ = must_be_read_only_ = true;
  answered_unknown_ = false;
}

void Runner::check_stats() {
  const Stats stats = db_->stats();
  check_events();  // with threads, a failure can happen just before stats()
  if (stats.read_only && !read_only_) counters_.add("read-only");
  read_only_ = stats.read_only;
  require(read_only_ || !must_be_read_only_ || config_.threads, "the database is not read-only after a failed sync or log write");
  require(!read_only_ || may_be_read_only_, "read-only without a failed write or sync: " + stats.read_only_reason);
  require(stats.seq == now().seq, "stats: seq is " + std::to_string(stats.seq) + ", not " + std::to_string(now().seq));
  require(stats.epoch == last_epoch_, "the epoch changed while the database was open");
  require(stats.durable_seq <= stats.seq, "durable_seq is above seq");
  require(stats.flushed_seq <= stats.seq, "flushed_seq is above seq");
  require(stats.purged_seq <= stats.flushed_seq, "purged_seq is above flushed_seq");
  require(stats.purged_seq >= purged_seq_, "purged_seq went down");
  for (size_t i = disk_safe_ + 1; i < points_.size(); ++i) {
    if (points_[i].state.seq <= stats.durable_seq) disk_safe_ = i;
  }
  if (stats.purged_seq > purged_seq_) {
    purged_seq_ = stats.purged_seq;
    counters_.add("purge completed");
    if (!config_.threads) count_live_marks();
    check_purged(purged_seq_, "after a purge");
  }
}

void Runner::after_call() {
  check_events();
  call_start_ = fs_.event_count();
  if (disk_.stopped()) {
    Dice dice(config_.seed ^ (disk_.operations() * 7919));
    if (config_.crash_at > 0) crashed_ = true;
    return crash(crash_kind_, dice);
  }
  check_stats();
}

}  // namespace vw::model
