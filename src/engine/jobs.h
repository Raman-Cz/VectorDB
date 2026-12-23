// Who does what, and when: the queue of the callers, the committer's thread, the flush worker, and
// the job worker for merges, graphs and purges (jobs_merge.cpp).
// Promise: manual mode runs the same steps as the threads do, but only when the test asks. Every
// call ends, also when the disk has failed.
// Design: docs/DESIGN.md sections 4, 8 and 16 (manual mode).
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "engine/committer.h"
#include "engine/flush.h"
#include "engine/graph_job.h"
#include "engine/merge.h"
#include "engine/types.h"

namespace vw {

inline constexpr uint64_t kLookAfterMs = 1000;  // for a merge, after writes
inline constexpr uint64_t kPurgeLookMs = 50;    // a purge looks this often whether a search still uses an old file
inline constexpr uint64_t kQueueBytes = uint64_t{128} << 20;  // of calls that wait; then callers wait to enter

class Jobs {
 public:
  Jobs(Shared& shared, std::unique_ptr<Committer> committer) : shared_(shared), committer_(std::move(committer)) {}
  ~Jobs();
  Jobs(const Jobs&) = delete;
  Jobs& operator=(const Jobs&) = delete;

  // Starts the threads. In manual mode there are none. It throws if a thread cannot start, and then
  // stop() ends those that run.
  void start();

  // Returns when the level is reached, or with the error.
  Result<WriteResult> write(Call call, Durability level);
  Result<uint64_t> flush();
  // See Committer::hold_files(). Any thread may call it.
  Result<std::shared_ptr<const FileHold>> hold_files(HoldLog log = HoldLog::kSynced);
  // Looks for merges now. It also tries those again that wait after an error.
  Status merge();
  // Starts a purge and returns its target.
  Result<uint64_t> purge();
  std::string job_error() const;
  void fill_purge(Stats& out) const;
  // Ends the threads and seals the log. If the engine only reads since an error, this is the answer.
  // The second call does nothing.
  Status stop();

  const View& view() const { return committer_->view(); }
  uint64_t epoch() const { return committer_->epoch(); }

  // --- Manual mode. ---
  std::vector<Step> possible_steps() const;
  Status run_step(Step step);

 private:
  // The oldest sealed memtable on its way through the flush worker, or one job on its way through
  // the job worker. One flush and one job run at a time.
  enum class Stage { kNone, kReady, kBuilding, kBuilt };

  void run_committer();
  void run_flusher();
  // One turn of the committer. It takes calls from the front of `taken`. After a disk error it
  // answers all of them.
  void take_turn(std::deque<Waiting*>& taken);
  void work(std::deque<Waiting*>& taken);  // publish, commit, timers, seal
  // The last net under each thread. The parts below it handle a failed allocation themselves. If one
  // gets through, nobody knows what is half done, so the engine only reads from then on.
  template <typename Work>
  void or_stop(const Work& work);
  static void refuse_all(std::deque<Waiting*>& taken, const Status& status) noexcept;
  Status take_from_queue(std::deque<Waiting*>& taken);  // needs mutex_
  bool must_wake(const std::deque<Waiting*>& taken) const;
  std::chrono::milliseconds wait_time() const;
  bool retry_is_due() const;
  bool flush_is_asked() const;
  void wake_flush_callers();
  void answer_holds();

  // These run on the committer's thread, or on the caller's in manual mode. They need turn_.
  Status seal_memtable();
  Status publish_built();
  void offer_flush();
  // Manual mode. The first one is the next step towards a flush of everything.
  Status flush_in_steps();
  Status run_flush_build();
  Status run_merge_build();
  Status run_merge_publish();
  // This runs on the flush worker, or on the caller's thread in manual mode.
  Status build_ready();

  // --- Merges and purges. ---
  void run_worker();
  // These run on the committer's thread, or on the caller's in manual mode. They need turn_.
  std::optional<Job> next_job() const;
  Status look_for_job();  // gives the worker its next job, or runs the next steps of a purge
  void offer_next_job();
  void offer_job(Job work);
  Status publish_job();
  uint64_t look_at_ms() const;
  // On the job worker, or on the caller's thread in manual mode.
  Status build_job();
  // Keeps the result for job_error(), and gives it back.
  Status note_job(const Status& status);
  Status run_purge_step();

  Shared& shared_;
  const std::unique_ptr<Committer> committer_;
  mutable std::mutex turn_;   // whoever holds it is the committer; taken before mutex_

  mutable std::mutex mutex_;  // protects every member below, except the threads
  std::condition_variable wake_committer_;
  std::condition_variable wake_flusher_;
  std::condition_variable wake_worker_;
  std::condition_variable room_;     // the queue has space again
  std::condition_variable flushed_;  // a flush was published or failed
  std::deque<Waiting*> queue_;
  struct HoldCall {
    HoldLog log = HoldLog::kSynced;
    std::promise<Result<std::shared_ptr<const FileHold>>> answer;
  };
  std::deque<HoldCall> hold_calls_;
  uint64_t queued_bytes_ = 0;        // of calls without an answer
  Stage stage_ = Stage::kNone;
  std::shared_ptr<const SealedSet> flushing_;
  std::optional<Result<FlushResult>> built_;
  uint64_t retry_at_ms_ = 0;         // steady clock; no new try of a flush before it
  uint64_t flush_target_ = 0;        // the highest seq that a flush() waits for
  uint64_t flush_failures_ = 0;
  Status last_failure_;
  bool stopping_ = false;
  Stage job_stage_ = Stage::kNone;
  std::optional<Job> job_;
  std::vector<uint64_t> job_sources_;
  std::optional<Result<JobResult>> job_built_;
  Status job_status_;                // of the last one that ended
  // Mutable, because possible_steps() looks for a job too.
  mutable bool look_now_ = true;     // something changed that can start a job
  mutable bool try_failed_jobs_ = false;
  uint64_t purge_target_ = 0;
  Status purge_status_;              // the last error of a part of the purge, or the result of its last step
  Status flush_status_;              // of the last one that ended

  // Only the committer's thread uses these two.
  uint64_t looked_at_ms_ = 0;        // steady clock
  uint64_t looked_seq_ = 0;
  std::atomic<bool> stop_graph_{false};  // set by stop(): a build can take minutes
  bool stopped_ = false;  // only stop() uses it
  std::thread committer_thread_;
  std::thread flusher_thread_;
  std::thread worker_thread_;
};

template <typename Work>
void Jobs::or_stop(const Work& work) {
  try {
    work();
  } catch (const std::exception&) {
    VW_PROBE("engine.exception_in_the_last_net");
    shared_.health.stop_writing({Code::kOutcomeUnknown, "out of memory"});
    wake_committer_.notify_one();
    wake_flush_callers();
  }
}

}  // namespace vw
