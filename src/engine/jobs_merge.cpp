// The merge queue: one job worker, and one merge, one graph or one part of a purge at a time.
#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/plant.h"
#include "engine/jobs.h"
#include "engine/no_throw.h"

namespace vw {

namespace {

Result<JobResult> run_job(Shared& shared, Job work, const std::atomic<bool>& stop) {
  if (auto* rewrite = std::get_if<Rewrite>(&work)) {
    VW_ASSIGN(RewriteResult result, build_rewrite(shared, std::move(*rewrite)));
    return JobResult(std::move(result));
  }
  VW_ASSIGN(GraphResult result, build_graph(shared, std::move(std::get<GraphBuild>(work)), stop));
  return JobResult(std::move(result));
}

}  // namespace

// --- Callers ---

// Without a request, the engine looks for merges after each flush and after writes. So this call
// only ends the waits after errors.
Status Jobs::merge() {
  if (shared_.health.read_only()) return shared_.health.error();
  {
    std::lock_guard lock(mutex_);
    try_failed_jobs_ = look_now_ = true;
  }
  wake_committer_.notify_one();
  return {};
}

Result<uint64_t> Jobs::purge() {
  if (shared_.health.read_only()) return shared_.health.error();
  const uint64_t target = view().get()->snapshot.seq;
  if (view().purged_seq.load() >= target) return target;
  {
    std::lock_guard lock(mutex_);
    purge_target_ = std::max(purge_target_, target);
    if (!VW_PLANT("engine.purge_without_flush")) flush_target_ = std::max(flush_target_, target);
    try_failed_jobs_ = look_now_ = true;
    // An error in the stats means that this purge is held up, and the new try has not failed.
    if (!VW_PLANT("service.new_purge_shows_the_old_error")) purge_status_ = flush_status_ = Status();
  }
  wake_committer_.notify_one();
  return target;
}

std::string Jobs::job_error() const {
  std::lock_guard lock(mutex_);
  return job_status_.ok() ? "" : job_status_.to_string();
}

Status Jobs::note_job(const Status& status) {
  std::lock_guard lock(mutex_);
  job_status_ = copy_of(status);
  return copy_of(status);
}

void Jobs::fill_purge(Stats& out) const {
  std::lock_guard lock(mutex_);
  out.purge_target = std::max(purge_target_, view().purge_target.load());
  if (out.purged_seq >= out.purge_target) return;
  // The purge begins after its flush.
  const Status& status = out.flushed_seq < out.purge_target ? flush_status_ : purge_status_;
  if (!status.ok()) out.purge_error = status.to_string();
}

// --- The committer ---

std::optional<Job> Jobs::next_job() const {
  uint64_t target = 0;
  bool try_failed = false;
  {
    std::lock_guard lock(mutex_);
    target = purge_target_;
    try_failed = std::exchange(try_failed_jobs_, false);
    look_now_ = false;
  }
  if (try_failed) committer_->forget_failed_jobs();
  committer_->ask_purge(target);
  return committer_->next_job();
}

uint64_t Jobs::look_at_ms() const {
  if (committer_->has_purge()) return looked_at_ms_ + kPurgeLookMs;
  const bool new_marks = looked_seq_ != view().get()->snapshot.seq;
  if (new_marks || committer_->has_failed_jobs()) return looked_at_ms_ + kLookAfterMs;
  return looked_at_ms_ + 60 * kLookAfterMs;  // only for the purge age
}

Status Jobs::look_for_job() {
  bool built = false;
  bool look = false;
  {
    std::lock_guard lock(mutex_);
    built = job_stage_ == Stage::kBuilt;
    look = built || (job_stage_ == Stage::kNone && look_now_);
    if (!look && job_stage_ != Stage::kNone) {
      look_now_ = false;  // the end of the job looks again
      return {};
    }
  }
  if (built) static_cast<void>(publish_job());  // an error is kept for job_error()
  if (!look && shared_.env.clock.steady_ms() < look_at_ms()) return {};
  // First, so that a look that ends without memory is not repeated at once.
  looked_at_ms_ = shared_.env.clock.steady_ms();
  looked_seq_ = view().get()->snapshot.seq;
  offer_next_job();
  return {};
}

void Jobs::offer_next_job() {
  while (!shared_.health.read_only()) {
    if (auto work = next_job()) {
      offer_job(*std::move(work));
      break;
    }
    if (!committer_->purge_can_go_on()) break;
    if (!run_purge_step().ok()) break;
  }
}

void Jobs::offer_job(Job work) {
  {
    std::lock_guard lock(mutex_);
    job_sources_.clear();
    if (const auto* rewrite = std::get_if<Rewrite>(&work)) {
      for (const LiveSegment& source : rewrite->sources) job_sources_.push_back(source.entry.number);
    } else {
      job_sources_.push_back(std::get<GraphBuild>(work).segment.entry.number);
    }
    job_ = std::move(work);
    job_stage_ = Stage::kReady;
  }
  wake_worker_.notify_one();
}

Status Jobs::publish_job() {
  std::optional<Result<JobResult>> built;
  std::vector<uint64_t> sources;
  {
    std::lock_guard lock(mutex_);
    VW_CHECK(job_stage_ == Stage::kBuilt);
    built = std::exchange(job_built_, std::nullopt);
    sources = std::move(job_sources_);
  }
  const bool of_purge = committer_->is_purge_part(sources);
  const Status status = built->ok() ? committer_->publish_job(std::move(*built).value()) : copy_of(built->status());
  if (!status.ok() && !shared_.health.read_only()) static_cast<void>(committer_->note_failed_job(sources, status));
  {
    std::lock_guard lock(mutex_);
    job_stage_ = Stage::kNone;
    if (of_purge && !status.ok()) purge_status_ = copy_of(status);
  }
  return note_job(status);
}

// Every part has worked before the first step, so the result replaces the error of a part.
Status Jobs::run_purge_step() {
  const Status status = committer_->run_purge_step();
  {
    std::lock_guard lock(mutex_);
    purge_status_ = copy_of(status);
  }
  return note_job(status);
}

// --- The worker ---

Status Jobs::build_job() {
  std::optional<Job> work;
  {
    std::lock_guard lock(mutex_);
    VW_CHECK(job_stage_ == Stage::kReady);
    job_stage_ = Stage::kBuilding;
    work = std::exchange(job_, std::nullopt);
  }
  auto built = no_throw([&] { return run_job(shared_, *std::move(work), stop_graph_); });
  // A purge waits until nobody uses the old segments. This must not be the worker itself.
  work.reset();
  const Status status = copy_of(built.status());
  {
    std::lock_guard lock(mutex_);
    job_built_ = std::move(built);
    job_stage_ = Stage::kBuilt;
  }
  wake_committer_.notify_one();
  return status;
}

void Jobs::run_worker() {
  while (true) {
    {
      std::unique_lock lock(mutex_);
      wake_worker_.wait(lock, [&] { return stopping_ || job_stage_ == Stage::kReady; });
      if (stopping_) return;
    }
    or_stop([&] { static_cast<void>(build_job()); });  // the committer gets the result, with its error
  }
}

// --- Manual mode ---

Status Jobs::run_merge_build() {
  {
    std::lock_guard turn(turn_);
    auto work = next_job();
    if (!work.has_value()) return invalid("no merge is needed now");
    offer_job(*std::move(work));
  }
  const Status built = build_job();
  if (built.ok()) return built;
  std::lock_guard turn(turn_);
  return publish_job();  // it handles the error
}

Status Jobs::run_merge_publish() {
  Stage stage = Stage::kNone;
  {
    std::lock_guard lock(mutex_);
    stage = job_stage_;
  }
  if (stage == Stage::kBuilt) return publish_job();
  if (stage == Stage::kNone && committer_->purge_can_go_on()) return run_purge_step();
  return committer_->delete_files();
}

}  // namespace vw
