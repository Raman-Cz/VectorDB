#include "engine/committer.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/plant.h"
#include "engine/flush.h"

namespace vw {
Committer::Committer(Shared& shared, State state, store::Manifest manifest, wal::LogWriter log,
                     std::vector<uint64_t> old_logs)
    : shared_(shared), epoch_(manifest.epoch), first_new_file_(shared.next_file.load()), state_(std::move(state)), manifest_(std::move(manifest)), log_(std::move(log)) {
  // The first publish, which is a part of the open, deletes the old ones. So nobody needs their length.
  for (const uint64_t number : old_logs) logs_.push_back({number, 0});
  logs_.push_back({log_.number(), 0});
  view_.durable_seq = view_.flushed_seq = manifest_.flushed_seq;
  view_.purged_seq = manifest_.purge_completed;
  // A purge that a crash has ended goes on. Its caller may still wait for it.
  if (manifest_.purge_started > manifest_.purge_completed) view_.purge_target = purge_target_ = manifest_.purge_started;
}

Status Committer::stop_on(const Status& error) noexcept {
  if (!error.ok() && !VW_PLANT("engine.goes_on_after_an_error")) shared_.health.stop_writing(error);
  return copy_of(error);
}

// --- Groups ---

void Committer::commit(std::deque<Waiting*>& waiting) {
  std::vector<Waiting*> members;
  size_t at = 0;
  bool filled = false;
  const Status done = no_throw([&] {
    VW_ASSIGN(const uint64_t free_disk, shared_.env.fs.free_space(shared_.folder));
    const std::shared_ptr<const Published> view = view_.get();
    Group group(state_, *view, shared_, free_disk);
    bool sync = false;
    VW_TRY(fill_group(waiting, at, group, members, sync));
    filled = true;
    return members.empty() ? Status() : write_group(group, members, sync);
  });
  if (done.ok()) return;
  // Nothing of the group is in the log.
  for (Waiting* member : members) member->refuse(done);
  if (filled || at >= waiting.size()) return;
  // This call was perhaps half evaluated, so it cannot wait for another try. Its answer also makes
  // sure that the queue gets shorter each time.
  waiting[at]->refuse(done);
  waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(at));
}

bool Committer::can_commit(const std::deque<Waiting*>& waiting) const {
  if (waiting.empty() || !puts_must_wait()) return !waiting.empty();
  if (VW_PLANT("engine.deletes_wait_behind_a_put")) return is_delete(waiting.front()->call);
  return std::ranges::any_of(waiting, [](const Waiting* call) { return is_delete(call->call); });
}

Status Committer::fill_group(std::deque<Waiting*>& waiting, size_t& at, Group& group, std::vector<Waiting*>& members, bool& sync) {
  while (at < waiting.size()) {
    Waiting& next = *waiting[at];
    // Later, nothing may fail between the queue and the group.
    if (members.size() == members.capacity()) members.reserve(2 * members.size() + 16);
    Result<bool> added = false;
    if (!is_delete(next.call) && flush_needs_space()) {
      added = Status(Code::kResourceExhausted, "puts are refused until a flush works again. The last one failed: " + flush_error_.message());
    } else if (!is_delete(next.call) && puts_must_wait()) {
      if (!shared_.options.manual && flush_error_.ok()) {
        if (VW_PLANT("engine.deletes_wait_behind_a_put")) break;
        ++at;
        continue;
      }
      // A wait could last for ever.
      const std::string why = flush_error_.ok() ? "nobody else runs it in manual mode" : "the last one failed: " + flush_error_.to_string();
      added = Status(Code::kResourceExhausted, "two memtables wait for their flush, and " + why);
    } else {
      added = group.offer(next.call);
    }
    if (added.ok() && !added.value()) break;
    waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(at));
    if (added.ok()) {
      members.push_back(&next);
      sync = sync || next.level == Durability::kDisk;
    } else {
      next.refuse(added.status());
    }
  }
  // The rows of a memtable reserve up to five times their size. A flush gives the rest back.
  memory_is_short_ = group.memory_is_short() && !VW_PLANT("engine.full_memory_starts_no_flush");
  return {};
}

// An error is the answer for all members: they are surely not in the log. Otherwise each of them has
// its answer.
Status Committer::write_group(Group& group, std::vector<Waiting*>& members, bool sync) {
  // A worker can have failed since the group began. Nothing of it is in the log yet.
  VW_TRY(check_health());
  std::vector<WriteResult> results;
  results.reserve(members.size());
  Status written = in_change([&] { return log_and_apply(group, members, sync, results); });
  if (written.code() == Code::kResourceExhausted) return written;  // no memory before the write
  if (!written.ok()) {
    static_cast<void>(stop_on(written));
    written = no_throw([&] { return Status(Code::kOutcomeUnknown, "the write may or may not exist after the database is opened again: " + written.to_string()); });
    if (written.code() != Code::kOutcomeUnknown) written = {Code::kOutcomeUnknown, "out of memory"};
  }
  for (size_t i = 0; i < members.size(); ++i) {
    if (written.ok()) {
      members[i]->finish(std::move(results[i]));
    } else {
      members[i]->refuse(written);
    }
  }
  members.clear();
  return {};
}

Status Committer::log_and_apply(Group& group, const std::vector<Waiting*>& members, bool sync, std::vector<WriteResult>& results) {
  const uint64_t time_ms = shared_.env.clock.wall_ms();
  const uint64_t now = VW_PLANT("engine.age_by_the_wall_clock") ? time_ms : shared_.env.clock.steady_ms();
  if (group.logged() > 0) {
    last_write_ms_ = now;
    if (!log_.has_unsynced()) unsynced_since_ms_ = now;
    VW_TRY(log_.append(group.logged(), state_.seq() + 1, time_ms, group.payload()).status());
    ++groups_since_seal_;
  }
  // The sync also counts for a request that changes nothing: its answer tells about earlier ones.
  // The flush worker can fail between the write and the sync. No sync may follow then.
  if (group.logged() == 0 && VW_PLANT("engine.empty_write_confirms_too_early")) sync = false;
  if (sync) VW_TRY(check_health());
  if (sync && !VW_PLANT("engine.answers_before_sync")) VW_TRY(log_.sync());
  for (Entry& entry : group.entries()) {
    const Applied applied = entry.logged ? state_.apply(std::move(entry.change), time_ms, std::move(entry.memory)) : Applied();
    if (applied.removes() && !first_removal_ms_.has_value()) first_removal_ms_ = now;
    WriteResult& result = results.emplace_back(std::move(entry.result));
    result.seq = state_.seq();
    result.epoch = epoch_;
    result.durability = sync || !log_.has_unsynced() ? Durability::kDisk : Durability::kOs;
    const bool is_set = std::holds_alternative<SetCall>(members[results.size() - 1]->call);
    result.changed = is_set ? applied.replaced : 0;
    result.inserted = applied.inserted;
    result.replaced = is_set ? 0 : applied.replaced;
    result.deleted = applied.deleted;
  }
  const auto show_durable = [&] {
    if (!log_.has_unsynced()) view_.durable_seq = state_.seq();
  };
  if (VW_PLANT("engine.durable_before_visible")) show_durable();
  if (group.logged() > 0) {
    memtable_bytes_ = state_.growing_bytes();
    publish_view();
  }
  show_durable();  // after the rows, so nobody sees a durable_seq above the seq
  return {};
}

void Committer::publish_view() {
  if (VW_PLANT("engine.view_not_published")) return;
  view_.set(state_.publish());
  view_.waiting_memtables = sealed_.size();
}

// --- The log ---

Status Committer::sync_log() {
  VW_TRY(check_health());
  if (!VW_PLANT("engine.timed_sync_does_nothing")) VW_TRY(stop_on(in_change([&] { return log_.sync(); })));
  view_.durable_seq = state_.seq();
  return {};
}

Status Committer::seal_log() {
  return can_seal_log() ? end_log() : check_health();
}

Status Committer::end_log() {
  VW_TRY(check_health());
  const Status sealed = in_change([&] { return log_.seal(state_.seq() + 1, shared_.env.clock.wall_ms()); });
  if (sealed.code() == Code::kResourceExhausted) return sealed;  // no memory, and the log goes on
  VW_TRY(stop_on(sealed));
  view_.durable_seq = state_.seq();
  groups_since_seal_ = 0;
  last_seal_ = log_.durable_group();
  return {};
}

Status Committer::close_log() {
  VW_TRY(end_log());
  if (VW_PLANT("engine.close_does_not_publish")) return {};
  return no_throw([&] {
    return publish_manifest(manifest_, true).with_context("every write is safe, but the manifest could not note the end of the log");
  });
}

Result<std::shared_ptr<const FileHold>> Committer::hold_files(HoldLog log) {
  // The manifest can hold a mark whose new row is only in the log. So the log belongs to the set.
  if (log == HoldLog::kSynced && !VW_PLANT("engine.hold_without_sync")) VW_TRY(sync_log());
  std::vector<LogPart> logs = logs_;
  logs.back().bytes = log_.complete_size();
  store::Manifest manifest = manifest_;
  if (log == HoldLog::kSynced) manifest.durable_group = log_.durable_group();
  return std::make_shared<const FileHold>(shared_.held, std::move(manifest), std::move(logs), state_.seq());
}

std::optional<uint64_t> Committer::ms_until_timer() const {
  if (shared_.health.read_only()) return std::nullopt;
  const uint64_t now = shared_.env.clock.steady_ms();
  std::optional<uint64_t> wait;
  const auto at = [&](uint64_t due) {
    const uint64_t left = due > now ? due - now : 0;
    wait = std::min(wait.value_or(left), left);
  };
  if (has_unsynced()) at(unsynced_since_ms_ + kSyncAfterMs);
  if (can_seal_log()) at(last_write_ms_ + kSealAfterMs);
  if (!shared_.unused.empty() && !VW_PLANT("engine.old_files_not_tried_again")) at(delete_again_ms_);
  return wait;
}

Status Committer::run_timers() {
  const uint64_t now = shared_.env.clock.steady_ms();
  if (!shared_.unused.empty() && now >= delete_again_ms_ && !VW_PLANT("engine.old_files_not_tried_again")) VW_TRY(delete_files());
  if (can_seal_log() && now >= last_write_ms_ + kSealAfterMs) return seal_log();
  if (has_unsynced() && now >= unsynced_since_ms_ + kSyncAfterMs) return sync_log();
  return {};
}

// --- Flush ---

bool Committer::memtable_is_full() const {
  return memtable_bytes_ >= shared_.options.flush_bytes || log_.size() >= shared_.options.log_flush_bytes;
}

bool Committer::wants_flush() const {
  if (!has_unsealed() || sealed_.size() >= kMaxSealed) return false;
  const bool old_removal = first_removal_ms_.has_value() &&
                           shared_.env.clock.steady_ms() >= *first_removal_ms_ + shared_.options.purge_age_ms;
  // Puts are refused until a flush has worked, and a refused put asks for nothing. So the flush must
  // come by itself. Jobs waits kRetryAfterMs between two tries. A sealed memtable is tried by Jobs.
  const bool after_full_disk = flush_needs_space() && sealed_.empty() && !VW_PLANT("engine.full_disk_refuses_for_ever");
  // A smaller gain would only make many small segments.
  const bool gives_memory = memory_is_short_ && state_.bytes_for_flush() >= shared_.options.memory_budget / 64;
  return memtable_is_full() || old_removal || after_full_disk || gives_memory;
}

Status Committer::seal_memtable() {
  VW_TRY(check_health());
  VW_TRY(sync_log());  // rotate() refuses without it
  const uint64_t number = shared_.take_file_number();
  const Status sealed = in_change([&] {
    VW_ASSIGN(wal::LogWriter next, log_.rotate(shared_.env.fs, shared_.folder, number));
    logs_.back().bytes = log_.size();
    log_ = std::move(next);
    logs_.push_back({number, 0});
    groups_since_seal_ = 0;
    first_removal_ms_.reset();
    add_sealed(state_.seal(number, log_.next_group()));
    publish_view();
    return Status();
  });
  if (sealed.code() != Code::kResourceExhausted) return stop_on(sealed);
  flush_error_ = copy_of(sealed);  // a flush that cannot begin has failed too
  return sealed;
}

void Committer::add_sealed(std::shared_ptr<const SealedSet> sealed) {
  last_sealed_seq_ = sealed->seq;
  memtable_bytes_ = 0;
  sealed_.push_back(std::move(sealed));
}

Status Committer::publish_manifest(store::Manifest next, bool at_close) {
  Fs& fs = shared_.env.fs;
  const bool without_names = VW_PLANT("engine.new_files_folder_not_synced");
  const bool without_log = VW_PLANT("engine.log_not_synced_before_publish");
  const bool without_group = VW_PLANT("engine.durable_group_not_stored");

  // The names of the new files first, then the log: a mark in the manifest can belong to a request
  // that is not synced yet, and a power cut must not keep the mark and lose the request.
  if (!without_names) VW_TRY(stop_on(in_change([&] { return fs.sync_folder(shared_.folder); })));
  if (!without_log) VW_TRY(sync_log());
  next.generation = manifest_.generation + 1;
  next.next_file_number = shared_.next_file.load();
  // Only a close names a seal here. So an open can tell its seal from one that came after a pause. A
  // seal holds no request, so nothing loses its proof.
  const bool other_seal = !at_close && last_seal_ == log_.durable_group() && !VW_PLANT("engine.every_seal_looks_like_a_close");
  const uint64_t safe_group = log_.durable_group() - (other_seal ? 1 : 0);
  next.durable_group = without_group ? next.first_group - 1 : std::max(safe_group, next.first_group - 1);
  const Status published = in_change([&] { return store::publish_manifest(fs, shared_.folder, next); });
  if (published.code() == Code::kResourceExhausted) return published;
  VW_TRY(stop_on(published));
  manifest_ = std::move(next);
  return {};
}

Status Committer::publish_flush(FlushResult& flush) {
  VW_TRY(check_health());
  VW_CHECK(!sealed_.empty() && sealed_.front() == flush.sealed);
  // Nothing has changed if this fails, so the same result can be published later.
  VW_TRY(no_throw([&] { return publish_manifest(manifest_after(flush)); }));
  // From here on the new files count. Only now may the old ones disappear.
  VW_TRY(stop_on(in_change([&] { return install_flush(flush); })));
  return delete_files();
}

store::Manifest Committer::manifest_after(FlushResult& flush) {
  const SealedSet& sealed = *flush.sealed;
  State::copy_new_marks(flush);
  store::Manifest next = manifest_;
  next.flushed_seq = sealed.seq;
  next.next_collection = sealed.next_collection;
  next.oldest_log = sealed.next_log;
  next.first_group = sealed.first_group;
  next.schemas.clear();
  for (const auto& schema : sealed.schemas) next.schemas.push_back(*schema);
  next.segments = state_.entries(sealed.seq);
  for (const FlushPart& part : flush.parts) next.segments.push_back(State::entry_with_marks(part.segment));

  // --- Planted bugs only. The function ends here in a normal run. ---
  if (VW_PLANT("engine.old_logs_deleted_first")) delete_logs_before(sealed.next_log);
  if (VW_PLANT("engine.flushed_seq_is_the_newest")) next.flushed_seq = state_.seq();
  if (VW_PLANT("engine.flushed_seq_plus_one")) ++next.flushed_seq;
  if (VW_PLANT("engine.next_collection_not_stored")) next.next_collection = manifest_.next_collection;
  if (VW_PLANT("engine.newest_schemas_stored")) {
    next.schemas.clear();
    for (const auto& schema : state_.schemas()) next.schemas.push_back(*schema);
  }
  return next;
}

Status Committer::install_flush(FlushResult& flush) {
  flush_error_ = {};
  sealed_.pop_front();
  leave_flush(shared_, flush);
  retire(state_.install(std::move(flush)));
  view_.flushed_seq = manifest_.flushed_seq;
  publish_view();
  const auto is_old = [&](const LogPart& log) { return log.number < manifest_.oldest_log; };
  for (const LogPart& log : logs_) {
    if (VW_PLANT("engine.old_logs_stay")) break;
    if (is_old(log)) shared_.unused.add(wal::log_name(log.number));
  }
  std::erase_if(logs_, is_old);
  return {};
}

// Only for a planted bug.
void Committer::delete_logs_before(uint64_t number) {
  for (const LogPart& log : logs_) {
    if (log.number < number) static_cast<void>(shared_.env.fs.remove(join_path(shared_.folder, wal::log_name(log.number))));
  }
}

Status Committer::note_failed_flush(const Status& error) {
  flush_error_ = copy_of(error);
  return delete_files();
}

void Committer::retire(std::vector<LiveSegment> gone) {
  for (const LiveSegment& segment : gone) {
    shared_.unused.add(store::file_name(store::FileKind::kSegment, segment.entry.number), segment.file->in_use());
    for (const auto& [field, number] : segment.entry.graphs) shared_.unused.add(store::file_name(store::FileKind::kGraph, number));
  }
}

Status Committer::delete_files() {
  // Without memory, the files stay for the next try. That is no error, like after a refused delete.
  const Status done = no_throw([&] { return delete_unused(shared_); });
  const bool refused = shared_.unused.any_free(*shared_.held);
  delete_wait_ms_ = refused ? std::min(std::max(2 * delete_wait_ms_, kRetryAfterMs), kLongestDeleteWaitMs) : 0;
  delete_again_ms_ = shared_.env.clock.steady_ms() + std::max(delete_wait_ms_, kRetryAfterMs);
  return shared_.health.read_only() ? done : Status();
}

bool Committer::can_delete_files() const {
  if (shared_.health.read_only() || VW_PLANT("engine.no_step_for_old_files")) return false;
  return shared_.env.clock.steady_ms() >= delete_again_ms_ && shared_.unused.any_free(*shared_.held);
}

}  // namespace vw
