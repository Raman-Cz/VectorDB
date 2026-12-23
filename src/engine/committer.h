// The one part that changes the database: it writes the log, applies requests and publishes files.
// Promise: a caller gets its answer after its level is reached, and never before. After a failed
// write of the log or a failed sync, nothing is written, published or deleted any more. No function
// here throws. Without memory it changes nothing and returns kResourceExhausted, or, in the middle
// of a change, it ends the writing.
// Design: docs/DESIGN.md sections 4, 5 (rotation, seal), 6 (publishing), 8 (merge) and 12 (purge).
// The part for merges and purges is in committer_jobs.cpp.
//
// One thread at a time uses this class. It has no threads and no locks of its own, except for the
// pointer that the readers take.
#pragma once

#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/group.h"
#include "engine/no_throw.h"
#include "engine/state.h"
#include "store/manifest.h"
#include "wal/wal.h"

namespace vw {

inline constexpr uint64_t kSyncAfterMs = 1000;  // an `os` write is safe from a power cut after this
inline constexpr uint64_t kSealAfterMs = 200;   // without writes
inline constexpr uint64_t kRetryAfterMs = 1000; // after a flush that failed
inline constexpr uint64_t kLongestWaitMs = 3'600'000;  // between two tries of a merge that fails
inline constexpr uint64_t kLongestDeleteWaitMs = 60'000;  // between two tries to delete an old file
inline constexpr size_t kMaxSealed = 2;         // sealed memtables that wait for their flush

// A call that waits for its answer.
struct Waiting {
  Waiting(Call the_call, Durability the_level)
      : call(std::move(the_call)), level(the_level), bytes(waiting_bytes(call)) {}
  // The caller can go on, and end this object, before set_value() has returned. So the promise
  // moves out first.
  void finish(Result<WriteResult> result) noexcept {
    std::promise<Result<WriteResult>> last = std::move(answer);
    last.set_value(std::move(result));
  }
  void refuse(const Status& status) noexcept { finish(copy_of(status)); }
  Call call;
  const Durability level;
  const uint64_t bytes;
  std::promise<Result<WriteResult>> answer;
};

// What every thread may look at.
class View {
 public:
  std::shared_ptr<const Published> get() const {
    std::lock_guard guard(mutex_);
    return published_;
  }
  void set(std::shared_ptr<const Published> next) {
    std::lock_guard guard(mutex_);
    published_.swap(next);
  }
  std::atomic<uint64_t> durable_seq{0};
  std::atomic<uint64_t> flushed_seq{0};
  std::atomic<uint64_t> purged_seq{0};
  std::atomic<uint64_t> purge_target{0};
  std::atomic<uint64_t> waiting_memtables{0};

 private:
  mutable std::mutex mutex_;  // protects only the pointer
  std::shared_ptr<const Published> published_ = std::make_shared<Published>();
};

class Committer {
 public:
  // `manifest` is the one on the disk.
  Committer(Shared& shared, State state, store::Manifest manifest, wal::LogWriter log, std::vector<uint64_t> old_logs);

  // Commits one group from `waiting`, and answers every call that it takes. A put or a set that must
  // wait for a flush stays in the queue, and the deletes and drops behind it pass, in their order.
  // Calls that run at the same time have no promised order, so nobody can see a wrong one.
  void commit(std::deque<Waiting*>& waiting);
  // commit() would take or refuse at least one of these now.
  bool can_commit(const std::deque<Waiting*>& waiting) const;
  // Two sealed memtables wait and the third is full. Only deletes go on.
  bool puts_must_wait() const { return memtable_is_full() && sealed_.size() >= kMaxSealed; }

  // --- The log. ---
  bool has_unsynced() const { return log_.has_unsynced(); }
  bool can_seal_log() const { return groups_since_seal_ > 0; }
  Status sync_log();
  Status seal_log();
  // For a close, when no thread runs any more. Seals the log, also one without any group. Then the
  // manifest names this seal. So a log that loses its end later is damaged at the next open, and not
  // only shorter.
  Status close_log();
  // Runs the timed sync, the seal and the deletes that were refused, if their time has come.
  Status run_timers();
  std::optional<uint64_t> ms_until_timer() const;

  // --- For a reader that is no search. ---
  // The files that hold the database as it is now, all safe on the disk. Nobody deletes them until
  // the FileHold ends. After that, the deletes follow within kRetryAfterMs, or with the next publish.
  Result<std::shared_ptr<const FileHold>> hold_files(HoldLog log = HoldLog::kSynced);

  // --- Flush. ---
  // The memtable or the log is full, or the log holds an old delete.
  bool wants_flush() const;
  // Requests that no sealed memtable holds yet.
  bool has_unsealed() const { return state_.seq() > last_sealed_seq_; }
  uint64_t sealed_seq() const { return last_sealed_seq_; }
  size_t sealed_count() const { return sealed_.size(); }
  std::shared_ptr<const SealedSet> oldest_sealed() const { return sealed_.empty() ? nullptr : sealed_.front(); }
  // Starts a new log and ends the memtable. kResourceExhausted: nothing changed.
  Status seal_memtable();
  // For the open, which has sealed the state itself.
  void add_sealed(std::shared_ptr<const SealedSet> sealed);
  // kResourceExhausted: nothing changed, and the same result can be published later.
  Status publish_flush(FlushResult& flush);
  // The last flush failed, and the engine goes on. After kResourceExhausted, puts and sets are
  // refused until a flush works again; after another error, only when they would have to wait for
  // it. The files that it leaves are deleted.
  Status note_failed_flush(const Status& error);

  // --- The merge queue: one job at a time. ---
  // The next merge, rewrite or graph, or nothing. A purge comes first, and it starts here. Call it
  // only while no job runs.
  std::optional<Job> next_job();
  // Discards the result if one of its sources is gone, and that is not an error.
  // kResourceExhausted: nothing changed, and the result is discarded too.
  Status publish_job(JobResult result);
  // These segments wait before the next try, and longer after each failure. In manual mode, the
  // test decides when to try again.
  Status note_failed_job(const std::vector<uint64_t>& sources, const Status& error);
  void forget_failed_jobs();
  bool has_failed_jobs() const { return !failed_.empty(); }

  // True if an old file can go now: no reader holds it, and the wait after a refused delete is over.
  // The wait doubles from kRetryAfterMs to kLongestDeleteWaitMs. An old file can hold deleted rows,
  // so the tries never end, also when nobody writes any more. With threads, run_timers() does them.
  bool can_delete_files() const;
  Status delete_files();

  // Asks for a purge of everything that is deleted up to this seq. The caller also asks for a flush.
  void ask_purge(uint64_t target) { view_.purge_target = purge_target_ = std::max(purge_target_, target); }
  // True if a purge must rewrite one of these segments.
  bool is_purge_part(const std::vector<uint64_t>& sources) const;
  // Asked and not complete.
  bool has_purge() const { return purge_target_ > manifest_.purge_completed; }
  // All rewrites are done, and nobody uses an old file any more. Call it only while no job runs.
  bool purge_can_go_on() const;
  // Publishes "started" or "complete". kResourceExhausted: a file is still there, or the disk is
  // full. Nothing changed, and the same step can run again.
  Status run_purge_step();

  const View& view() const { return view_; }
  uint64_t epoch() const { return epoch_; }

 private:
  Status check_health() const { return shared_.health.read_only() ? shared_.health.error() : Status(); }
  // Remembers an error after which nobody may write.
  Status stop_on(const Status& error) noexcept;
  bool memtable_is_full() const;
  // The last flush had no space for a file, or could not create one.
  bool flush_needs_space() const { return flush_error_.code() == Code::kResourceExhausted; }
  // Takes calls from `waiting` into the group. `members` are those that still need an answer. The calls
  // before `at` wait for a flush.
  Status fill_group(std::deque<Waiting*>& waiting, size_t& at, Group& group, std::vector<Waiting*>& members, bool& sync);
  Status write_group(Group& group, std::vector<Waiting*>& members, bool sync);
  Status log_and_apply(Group& group, const std::vector<Waiting*>& members, bool sync, std::vector<WriteResult>& results);
  void publish_view();
  Status end_log();
  Status publish_manifest(store::Manifest next, bool at_close = false);
  store::Manifest manifest_after(FlushResult& flush);  // copies the new marks into the files first
  Status install_flush(FlushResult& flush);
  void delete_logs_before(uint64_t number);
  // The files of these segments can go. Snapshots may still use them.
  void retire(std::vector<LiveSegment> gone);
  bool may_try(uint64_t segment) const;
  Rewrite rewrite_of(const Collection& collection, std::vector<LiveSegment> sources, bool must_go) const;
  void begin_purge();
  Status start_purge();
  std::optional<Rewrite> next_purge_part();
  std::optional<Job> choose_job();
  Status publish_part(RewriteResult& result);
  Status publish_part(GraphResult& result);
  Status complete_purge();
  Status check_folder();

  Shared& shared_;
  const uint64_t epoch_;           // of this run. A copy, because any thread may ask, and manifest_ changes
  const uint64_t first_new_file_;  // files with a lower number are from before this open
  State state_;
  store::Manifest manifest_;  // the last one that was published
  wal::LogWriter log_;
  std::vector<LogPart> logs_;        // every log in the folder, the current one last. Its length is in log_
  std::deque<std::shared_ptr<const SealedSet>> sealed_;  // from old to new
  uint64_t last_sealed_seq_ = 0;
  uint64_t groups_since_seal_ = 0;   // groups in the current log after its last seal
  std::optional<uint64_t> last_seal_;  // its group number, in any log of this run
  uint64_t unsynced_since_ms_ = 0;   // steady clock
  uint64_t last_write_ms_ = 0;       // steady clock
  uint64_t delete_again_ms_ = 0;     // steady clock
  uint64_t delete_wait_ms_ = 0;      // the last wait after a refused delete; 0 if none was refused
  // Steady clock; the oldest delete, replace or drop in the current log. Somebody can set the wall
  // clock back, and then the age would never be reached.
  std::optional<uint64_t> first_removal_ms_;
  uint64_t memtable_bytes_ = 0;
  bool memory_is_short_ = false;     // the last group has refused a request for this reason
  Status flush_error_;               // of the last flush, or of the last try to begin one

  struct Failed {
    uint64_t again_ms = 0;  // steady clock
    uint64_t wait_ms = 0;
  };
  std::map<uint64_t, Failed> failed_;  // by segment
  struct Purge {
    uint64_t seq = 0;            // of the flush before it
    std::vector<uint64_t> todo;  // segments with a marked row or a dropped field at the start
    bool started = false;        // the manifest says so; it still waits for the users of old files
    uint64_t again_ms = 0;       // steady clock
  };
  std::optional<Purge> purge_;
  uint64_t purge_target_ = 0;
  View view_;
};

}  // namespace vw
