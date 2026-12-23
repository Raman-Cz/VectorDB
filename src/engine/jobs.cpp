#include "engine/jobs.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/plant.h"
#include "engine/no_throw.h"

namespace vw {

// The way of a flush. stage_ says where it is, and mutex_ protects it.
//
//               committer: offer_flush()             flush worker: build_ready()
//   kNone ----------------------------> kReady ----------------------------> kBuilding
//     ^      (a sealed memtable waits)     ^                                     |
//     |                                    | committer: the build has failed,    | flush worker:
//     |                                    | it runs again after kRetryAfterMs   | the files are written,
//     |  committer: publish_built()        |                                     | or the build failed
//     +------------------------------------+------------- kBuilt <---------------+
//        (published, or the writing ended)                 ^    |
//                                                          +----+ committer: the publish has failed,
//                                                                 the same files are tried again
//
// job_stage_ is the same for a merge, a graph or a part of a purge, with the job worker
// (jobs_merge.cpp). In manual mode one thread does all of it, step by step.

namespace {

constexpr uint64_t kIdleMs = 60'000;  // a committer without work wakes up this often

Status closed() { return invalid("the database is closed"); }

}  // namespace

void Jobs::start() {
  if (shared_.options.manual) return;
  committer_thread_ = std::thread([this] { run_committer(); });
  flusher_thread_ = std::thread([this] { run_flusher(); });
  worker_thread_ = std::thread([this] { run_worker(); });
}

Jobs::~Jobs() {
  static_cast<void>(no_throw([&] { return stop(); }));
}

Status Jobs::stop() {
  if (std::exchange(stopped_, true)) return {};
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  if (!VW_PLANT("engine.close_waits_for_a_graph")) stop_graph_ = true;
  wake_committer_.notify_all();
  wake_flusher_.notify_all();
  wake_worker_.notify_all();
  room_.notify_all();
  flushed_.notify_all();
  if (committer_thread_.joinable()) committer_thread_.join();
  if (flusher_thread_.joinable()) flusher_thread_.join();
  if (worker_thread_.joinable()) worker_thread_.join();
  std::lock_guard turn(turn_);
  // Files that were built and not published are orphans. The next open deletes them.
  // An `os` write has got its answer already. This is the last chance to say that it may be lost.
  if (shared_.health.read_only()) return VW_PLANT("engine.close_hides_the_error") ? Status() : shared_.health.error();
  return VW_PLANT("engine.close_leaves_a_log_without_seal") ? committer_->seal_log() : committer_->close_log();
}

// --- Callers ---

Result<WriteResult> Jobs::write(Call call, Durability level) {
  Waiting waiting(std::move(call), level);
  auto answer = waiting.answer.get_future();
  if (shared_.options.manual) {
    std::deque<Waiting*> taken{&waiting};
    take_turn(taken);
    return answer.get();
  }
  {
    std::unique_lock lock(mutex_);
    // The queue holds only pointers, so a call that waits here needs the same memory as one inside. A
    // delete never waits here: puts that wait for a flush can fill the queue.
    const bool passes = is_delete(waiting.call) && !VW_PLANT("engine.deletes_wait_for_room");
    room_.wait(lock, [&] { return stopping_ || passes || queued_bytes_ == 0 || queued_bytes_ + waiting.bytes <= kQueueBytes; });
    if (stopping_) return closed();
    queue_.push_back(&waiting);
    queued_bytes_ += waiting.bytes;
  }
  wake_committer_.notify_one();
  return answer.get();
}

Result<uint64_t> Jobs::flush() {
  const uint64_t target = view().get()->snapshot.seq;
  const auto done = [&] { return view().flushed_seq.load() >= target; };
  if (shared_.options.manual) {
    while (!done()) {
      const Status step = flush_in_steps();
      // A flush is no write of its caller, so nothing of his has an unknown outcome.
      if (step.code() == Code::kOutcomeUnknown) return shared_.health.error();
      VW_TRY(step);
    }
    return target;
  }
  std::unique_lock lock(mutex_);
  const uint64_t failures = flush_failures_;
  flush_target_ = std::max(flush_target_, target);
  wake_committer_.notify_one();
  flushed_.wait(lock, [&] { return done() || stopping_ || shared_.health.read_only() || flush_failures_ != failures; });
  if (done()) return target;
  if (shared_.health.read_only()) return shared_.health.error();
  return stopping_ ? closed() : last_failure_;
}

// The committer answers it between two groups. A caller that only took turn_ could wait very long,
// because a busy committer takes it again at once.
Result<std::shared_ptr<const FileHold>> Jobs::hold_files(HoldLog log) {
  if (shared_.options.manual) {
    std::lock_guard turn(turn_);
    return committer_->hold_files(log);
  }
  std::future<Result<std::shared_ptr<const FileHold>>> answer;
  {
    std::lock_guard lock(mutex_);
    if (stopping_) return closed();
    HoldCall& call = hold_calls_.emplace_back();
    call.log = log;
    answer = call.answer.get_future();
  }
  wake_committer_.notify_one();
  return answer.get();
}

void Jobs::answer_holds() {
  std::deque<HoldCall> calls;
  bool stopping = false;
  {
    std::lock_guard lock(mutex_);
    calls.swap(hold_calls_);
    stopping = stopping_;
  }
  for (HoldCall& call : calls) {
    call.answer.set_value(no_throw([&]() -> Result<std::shared_ptr<const FileHold>> {
      if (stopping) return closed();
      return committer_->hold_files(call.log);
    }));
  }
}

Status Jobs::flush_in_steps() {
  if (shared_.health.read_only()) return shared_.health.error();
  Stage stage = Stage::kNone;
  {
    std::lock_guard lock(mutex_);
    stage = stage_;
  }
  if (stage == Stage::kReady) return build_ready();
  std::lock_guard turn(turn_);
  return stage == Stage::kNone ? seal_memtable() : publish_built();
}

// --- The committer ---

void Jobs::refuse_all(std::deque<Waiting*>& taken, const Status& status) noexcept {
  for (Waiting* waiting : taken) waiting->refuse(status);
  taken.clear();
}

void Jobs::take_turn(std::deque<Waiting*>& taken) {
  std::lock_guard turn(turn_);
  if (!shared_.health.read_only()) or_stop([&] { work(taken); });
  or_stop([&] { answer_holds(); });
  if (!shared_.health.read_only()) return;
  // Everybody who still waits gets an answer now. These calls are surely not in the log.
  refuse_all(taken, shared_.health.error());
  wake_flush_callers();
}

void Jobs::wake_flush_callers() {
  // The lock closes the moment between their last look and their sleep.
  { std::lock_guard lock(mutex_); }
  flushed_.notify_all();
}

void Jobs::work(std::deque<Waiting*>& taken) {
  if (!shared_.options.manual) {
    bool built = false;
    {
      std::lock_guard lock(mutex_);
      built = stage_ == Stage::kBuilt && retry_is_due();
    }
    if (built) static_cast<void>(publish_built());  // an error is kept for flush() and the next try
    if (!shared_.health.read_only()) static_cast<void>(no_throw([&] { return look_for_job(); }));
  }
  if (shared_.health.read_only()) return;
  if (!taken.empty()) committer_->commit(taken);
  if (!shared_.options.manual) static_cast<void>(committer_->run_timers());  // an error ends the writing
  bool asked = false;
  bool may_try = false;
  {
    std::lock_guard lock(mutex_);
    asked = flush_is_asked();
    may_try = retry_is_due();
  }
  if ((asked || committer_->wants_flush()) && may_try) static_cast<void>(seal_memtable());
}

bool Jobs::flush_is_asked() const {
  return flush_target_ > committer_->sealed_seq() && committer_->sealed_count() < kMaxSealed && !shared_.health.read_only();
}

bool Jobs::retry_is_due() const { return shared_.env.clock.steady_ms() >= retry_at_ms_; }

bool Jobs::must_wake(const std::deque<Waiting*>& taken) const {
  if (stopping_ || !queue_.empty() || !hold_calls_.empty()) return true;
  // The flush worker can have ended the writing. Then nothing else is left to do.
  if (shared_.health.read_only()) return !taken.empty();
  if (look_now_ || job_stage_ == Stage::kBuilt || (stage_ == Stage::kBuilt && retry_is_due())) return true;
  if (committer_->can_commit(taken)) return true;
  return flush_is_asked() && retry_is_due();
}

std::chrono::milliseconds Jobs::wait_time() const {
  uint64_t ms = committer_->ms_until_timer().value_or(kIdleMs);
  const uint64_t now = shared_.env.clock.steady_ms();
  if (retry_at_ms_ > now) ms = std::min(ms, retry_at_ms_ - now);
  if (job_stage_ == Stage::kNone && !shared_.health.read_only()) {
    const uint64_t look = look_at_ms();
    ms = std::min(ms, look > now ? look - now : 0);
  }
  return std::chrono::milliseconds(std::clamp<uint64_t>(ms, 1, kIdleMs));
}

Status Jobs::take_from_queue(std::deque<Waiting*>& taken) {
  // One by one: if there is no memory for the next one, it stays in the queue for the next turn.
  for (; !queue_.empty(); queue_.pop_front()) taken.push_back(queue_.front());
  return {};
}

void Jobs::run_committer() {
  const auto bytes_of = [](const std::deque<Waiting*>& calls) {
    uint64_t bytes = 0;
    for (const Waiting* waiting : calls) bytes += waiting->bytes;
    return bytes;
  };
  std::deque<Waiting*> taken;
  while (true) {
    {
      std::unique_lock lock(mutex_);
      wake_committer_.wait_for(lock, wait_time(), [&] { return must_wake(taken); });
      static_cast<void>(no_throw([&] { return take_from_queue(taken); }));
      if (stopping_ && queue_.empty()) break;
    }
    const uint64_t before = bytes_of(taken);
    take_turn(taken);
    const uint64_t answered = before - bytes_of(taken);
    if (answered == 0) continue;
    {
      std::lock_guard lock(mutex_);
      if (!VW_PLANT("engine.queue_never_gets_smaller")) queued_bytes_ -= answered;
    }
    room_.notify_all();
  }
  refuse_all(taken, closed());
  answer_holds();
}

// --- Flush ---

Status Jobs::seal_memtable() {
  const Status sealed = committer_->seal_memtable();
  {
    std::lock_guard lock(mutex_);
    if (!sealed.ok()) {
      flush_status_ = sealed;
      retry_at_ms_ = shared_.env.clock.steady_ms() + kRetryAfterMs;
      last_failure_ = copy_of(sealed);
      ++flush_failures_;
    }
  }
  if (!sealed.ok()) flushed_.notify_all();
  offer_flush();
  return sealed;
}

void Jobs::offer_flush() {
  {
    std::lock_guard lock(mutex_);
    if (stage_ != Stage::kNone) return;
    flushing_ = committer_->oldest_sealed();
    if (flushing_ == nullptr) return;
    stage_ = Stage::kReady;
  }
  wake_flusher_.notify_one();
}

Status Jobs::build_ready() {
  std::shared_ptr<const SealedSet> sealed;
  {
    std::lock_guard lock(mutex_);
    VW_CHECK(stage_ == Stage::kReady);
    stage_ = Stage::kBuilding;
    sealed = flushing_;
  }
  auto built = build_flush(shared_, std::move(sealed));
  const Status status = copy_of(built.status());
  {
    std::lock_guard lock(mutex_);
    built_ = std::move(built);
    stage_ = Stage::kBuilt;
    if (status.ok()) retry_at_ms_ = 0;
  }
  wake_committer_.notify_one();
  if (shared_.health.read_only() && !VW_PLANT("engine.failed_flush_wakes_nobody")) wake_flush_callers();
  if (status.ok() || !shared_.options.manual) return status;
  std::lock_guard turn(turn_);
  return publish_built();
}

Status Jobs::publish_built() {
  std::optional<Result<FlushResult>> built;
  {
    std::lock_guard lock(mutex_);
    VW_CHECK(stage_ == Stage::kBuilt);
    built = std::exchange(built_, std::nullopt);
  }
  const bool was_built = built->ok();
  const Status status = was_built ? committer_->publish_flush(built->value()) : copy_of(built->status());
  // A full disk or a failed read. The engine goes on, and the same step runs again later.
  const bool again = !status.ok() && !shared_.health.read_only();
  if (again) static_cast<void>(committer_->note_failed_flush(status));  // an error of it ends the writing
  {
    std::lock_guard lock(mutex_);
    if (!again) {
      stage_ = Stage::kNone;
      flushing_ = nullptr;
      look_now_ = true;  // a new segment can start a merge, and a purge waits for its flush
    } else if (was_built) {
      built_ = std::move(built);  // the files are good, so only the publish runs again
    } else {
      stage_ = Stage::kReady;
    }
    flush_status_ = status;
    if (!status.ok()) {
      retry_at_ms_ = shared_.env.clock.steady_ms() + kRetryAfterMs;
      last_failure_ = copy_of(status);
      ++flush_failures_;
    }
  }
  flushed_.notify_all();
  // The worker sleeps without a limit while nothing is ready. It waits for the time of the retry itself.
  if (again && !VW_PLANT("engine.failed_flush_not_tried_again")) wake_flusher_.notify_one();
  if (status.ok()) offer_flush();
  return status;
}

void Jobs::run_flusher() {
  while (true) {
    {
      std::unique_lock lock(mutex_);
      const auto ready = [&] { return stopping_ || (stage_ == Stage::kReady && retry_is_due()); };
      while (!ready()) {
        if (stage_ == Stage::kReady) {
          wake_flusher_.wait_for(lock, std::chrono::milliseconds(kRetryAfterMs / 4));
        } else {
          wake_flusher_.wait(lock);
        }
      }
      if (stopping_) return;
    }
    or_stop([&] { static_cast<void>(build_ready()); });  // the committer gets the result, with its error
  }
}

// --- Manual mode ---

std::vector<Step> Jobs::possible_steps() const {
  std::vector<Step> steps;
  if (!shared_.options.manual || stopped_ || shared_.health.read_only()) return steps;
  std::lock_guard turn(turn_);
  Stage flush = Stage::kNone;
  Stage job = Stage::kNone;
  bool flush_asked = false;
  {
    std::lock_guard lock(mutex_);
    flush = stage_;
    job = job_stage_;
    flush_asked = flush_is_asked();
  }
  if (flush == Stage::kReady || (flush == Stage::kNone && flush_asked)) steps.push_back(Step::kFlushBuild);
  if (flush == Stage::kBuilt) steps.push_back(Step::kFlushPublish);
  const bool free = job == Stage::kNone || VW_PLANT("engine.two_jobs_at_once");
  if (free && next_job().has_value()) steps.push_back(Step::kMergeBuild);
  const bool publish = job == Stage::kBuilt || (free && committer_->purge_can_go_on());
  if (publish || committer_->can_delete_files()) steps.push_back(Step::kMergePublish);
  if (committer_->has_unsynced()) steps.push_back(Step::kLogSync);
  if (committer_->can_seal_log()) steps.push_back(Step::kSeal);
  return steps;
}

Status Jobs::run_flush_build() {
  {
    std::lock_guard turn(turn_);
    if (committer_->oldest_sealed() == nullptr) VW_TRY(seal_memtable());  // a purge has asked for the flush
  }
  return build_ready();
}

Status Jobs::run_step(Step step) {
  if (shared_.health.read_only()) return shared_.health.error();
  const std::vector<Step> possible = possible_steps();
  if (std::ranges::find(possible, step) == possible.end()) return invalid("this step is not possible now");
  if (step == Step::kFlushBuild) return run_flush_build();
  if (step == Step::kMergeBuild) return run_merge_build();
  std::lock_guard turn(turn_);
  if (step == Step::kFlushPublish) return publish_built();
  if (step == Step::kMergePublish) return run_merge_publish();
  if (step == Step::kLogSync) return committer_->sync_log();
  return committer_->seal_log();
}

}  // namespace vw
