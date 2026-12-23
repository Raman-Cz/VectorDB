#include "engine/committer.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/plant.h"
#include "engine/flush.h"

namespace vw {
Committer::Committer(Shared& shared, State state, store::Manifest manifest, wal::LogWriter log,
                     std::vector<uint64_t> old_logs)
    : shared_(shared), first_new_file_(shared.next_file.load()), state_(std::move(state)), manifest_(std::move(manifest)), log_(std::move(log)) {
  // The first publish, which is a part of the open, deletes the old ones. So nobody needs their length.
  for (const uint64_t number : old_logs) logs_.push_back({number, 0});
  logs_.push_back({log_.number(), 0});
  view_.durable_seq = view_.flushed_seq = manifest_.flushed_seq;
  view_.purged_seq = manifest_.purge_completed;
  // A purge that a crash has ended goes on. Its caller may still wait for it.
  if (manifest_.purge_started > manifest_.purge_completed) purge_target_ = manifest_.purge_started;
}

Status Committer::stop_on(const Status& error) {
  if (VW_PLANT("engine.goes_on_after_an_error")) return error;
  if (!error.ok()) shared_.health.stop_writing(error);
  return error;
}

// --- Groups ---

void Committer::commit(std::deque<Waiting*>& waiting) {
  const auto free_disk = shared_.env.fs.free_space(shared_.folder);
  if (!free_disk.ok()) {
    waiting.front()->finish(free_disk.status());
    waiting.pop_front();
    return;
  }
  const std::shared_ptr<const Published> view = view_.get();
  Group group(state_, *view, shared_, free_disk.value());
  std::vector<Waiting*> members;
  bool sync = false;
  while (!waiting.empty()) {
    Waiting& next = *waiting.front();
    Result<bool> added = false;
    if (!is_delete(next.call) && flush_needs_space()) {
      added = Status(Code::kResourceExhausted, "puts are refused until a flush works again. The last one failed: " + flush_error_.message());
    } else if (!is_delete(next.call) && puts_must_wait()) {
      if (!shared_.options.manual && flush_error_.ok()) break;
      // A wait could last for ever.
      added = Status(Code::kResourceExhausted, "two memtables wait for their flush, and " +
                                                   (flush_error_.ok() ? "nobody else runs it in manual mode" : "the last one failed: " + flush_error_.to_string()));
    } else {
      added = group.offer(next.call);
    }
    if (added.ok() && !added.value()) break;
    waiting.pop_front();
    if (!added.ok()) {
      next.finish(added.status());
      continue;
    }
    members.push_back(&next);
    sync = sync || next.level == Durability::kDisk;
  }
  // The rows of a memtable reserve up to five times their size. A flush gives the rest back.
  memory_is_short_ = group.memory_is_short() && !VW_PLANT("engine.full_memory_starts_no_flush");
  if (!members.empty()) write_group(group, members, sync);
}

void Committer::write_group(Group& group, const std::vector<Waiting*>& members, bool sync) {
  const auto refuse = [&](const Status& status) {
    for (Waiting* member : members) member->finish(status);
  };
  // A worker can have failed since the group began. Nothing of it is in the log yet.
  if (const Status health = check_health(); !health.ok()) return refuse(health);
  const uint64_t time_ms = shared_.env.clock.wall_ms();
  const uint64_t now = VW_PLANT("engine.age_by_the_wall_clock") ? time_ms : shared_.env.clock.steady_ms();
  Status written;
  if (group.logged() > 0) {
    last_write_ms_ = now;
    if (!log_.has_unsynced()) unsynced_since_ms_ = now;
    written = log_.append(group.logged(), state_.seq() + 1, time_ms, group.payload()).status();
    ++groups_since_seal_;
  }
  // The sync also counts for a request that changes nothing: its answer tells about earlier ones.
  // The flush worker can fail between the write and the sync. No sync may follow then.
  if (group.logged() == 0 && VW_PLANT("engine.empty_write_confirms_too_early")) sync = false;
  if (written.ok() && sync) written = check_health();
  if (written.ok() && sync && !VW_PLANT("engine.answers_before_sync")) written = log_.sync();
  if (!written.ok()) {
    static_cast<void>(stop_on(written));
    return refuse({Code::kOutcomeUnknown, "the write may or may not exist after the database is opened again: " + written.to_string()});
  }
  std::vector<WriteResult> results;
  for (Entry& entry : group.entries()) {
    const Applied applied = entry.logged ? state_.apply(std::move(entry.change), time_ms, std::move(entry.memory)) : Applied();
    if (applied.removes() && !first_removal_ms_.has_value()) first_removal_ms_ = now;
    WriteResult& result = results.emplace_back(std::move(entry.result));
    result.seq = state_.seq();
    result.epoch = manifest_.epoch;
    result.durability = sync || !log_.has_unsynced() ? Durability::kDisk : Durability::kOs;
    const bool is_set = std::holds_alternative<SetCall>(members[results.size() - 1]->call);
    result.changed = is_set ? applied.replaced : 0;
    result.inserted = applied.inserted;
    result.replaced = is_set ? 0 : applied.replaced;
    result.deleted = applied.deleted;
  }
  if (!log_.has_unsynced()) view_.durable_seq = state_.seq();
  if (group.logged() > 0) {
    memtable_bytes_ = state_.growing_bytes();
    publish_view();
  }
  for (size_t i = 0; i < members.size(); ++i) members[i]->finish(std::move(results[i]));
}

void Committer::publish_view() {
  if (VW_PLANT("engine.view_not_published")) return;
  view_.set(state_.publish());
  view_.waiting_memtables = sealed_.size();
}

// --- The log ---

Status Committer::sync_log() {
  VW_TRY(check_health());
  if (!VW_PLANT("engine.timed_sync_does_nothing")) VW_TRY(stop_on(log_.sync()));
  view_.durable_seq = state_.seq();
  return {};
}

Status Committer::seal_log() {
  return can_seal_log() ? end_log() : check_health();
}

Status Committer::end_log() {
  VW_TRY(check_health());
  VW_TRY(stop_on(log_.seal(state_.seq() + 1, shared_.env.clock.wall_ms())));
  view_.durable_seq = state_.seq();
  groups_since_seal_ = 0;
  return {};
}

Result<std::shared_ptr<const FileHold>> Committer::hold_files(HoldLog log) {
  // The manifest can hold a mark whose new row is only in the log. So the log belongs to the set.
  if (log == HoldLog::kSynced && !VW_PLANT("engine.hold_without_sync")) VW_TRY(sync_log());
  std::vector<LogPart> logs = logs_;
  logs.back().bytes = log_.complete_size();
  return std::make_shared<const FileHold>(shared_.held, manifest_, std::move(logs), state_.seq());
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
  auto next = log_.rotate(shared_.env.fs, shared_.folder, number);
  if (next.status().code() == Code::kResourceExhausted) {
    flush_error_ = next.status();  // a flush that cannot begin has failed too
    return next.status();
  }
  VW_TRY(stop_on(next.status()));
  logs_.back().bytes = log_.size();
  log_ = std::move(next).value();
  logs_.push_back({number, 0});
  groups_since_seal_ = 0;
  first_removal_ms_.reset();
  add_sealed(state_.seal(number, log_.next_group()));
  publish_view();
  return {};
}

void Committer::add_sealed(std::shared_ptr<const SealedSet> sealed) {
  last_sealed_seq_ = sealed->seq;
  memtable_bytes_ = 0;
  sealed_.push_back(std::move(sealed));
}

Status Committer::publish_manifest(store::Manifest next) {
  Fs& fs = shared_.env.fs;
  // The names of the new files first, then the log: a mark in the manifest can belong to a request
  // that is not synced yet, and a power cut must not keep the mark and lose the request.
  if (!VW_PLANT("engine.new_files_folder_not_synced")) VW_TRY(stop_on(fs.sync_folder(shared_.folder)));
  if (!VW_PLANT("engine.log_not_synced_before_publish")) VW_TRY(sync_log());
  next.generation = manifest_.generation + 1;
  next.next_file_number = shared_.next_file.load();
  next.durable_group = VW_PLANT("engine.durable_group_not_stored") ? next.first_group - 1 : log_.durable_group();
  const Status published = store::publish_manifest(fs, shared_.folder, next);
  if (published.code() == Code::kResourceExhausted) return published;
  VW_TRY(stop_on(published));
  manifest_ = std::move(next);
  return {};
}

Status Committer::publish_flush(FlushResult& flush) {
  VW_TRY(check_health());
  VW_CHECK(!sealed_.empty() && sealed_.front() == flush.sealed);
  const SealedSet& sealed = *flush.sealed;
  State::copy_new_marks(flush);
  store::Manifest next = manifest_;
  next.flushed_seq = VW_PLANT("engine.flushed_seq_is_the_newest") ? state_.seq() : sealed.seq;
  if (VW_PLANT("engine.flushed_seq_plus_one")) ++next.flushed_seq;
  next.next_collection = VW_PLANT("engine.next_collection_not_stored") ? manifest_.next_collection : sealed.next_collection;
  next.oldest_log = sealed.next_log;
  next.first_group = sealed.first_group;
  next.schemas.clear();
  for (const auto& schema : VW_PLANT("engine.newest_schemas_stored") ? state_.schemas() : sealed.schemas) {
    next.schemas.push_back(*schema);
  }
  next.segments = state_.entries(sealed.seq);
  for (const FlushPart& part : flush.parts) next.segments.push_back(State::entry_with_marks(part.segment));
  if (VW_PLANT("engine.old_logs_deleted_first")) {
    for (const LogPart& log : logs_) {
      if (log.number < sealed.next_log) static_cast<void>(shared_.env.fs.remove(join_path(shared_.folder, wal::log_name(log.number))));
    }
  }
  const Status published = publish_manifest(std::move(next));
  VW_TRY(published);
  // From here on the new files count. Only now may the old ones disappear.
  flush_error_ = {};
  sealed_.pop_front();
  leave_flush(shared_, flush);
  retire(state_.install(std::move(flush)));
  view_.flushed_seq = manifest_.flushed_seq;
  publish_view();
  for (const LogPart& log : logs_) {
    if (log.number < manifest_.oldest_log && !VW_PLANT("engine.old_logs_stay")) shared_.unused.add(wal::log_name(log.number));
  }
  std::erase_if(logs_, [&](const LogPart& log) { return log.number < manifest_.oldest_log; });
  return delete_files();
}

Status Committer::note_failed_flush(const Status& error) {
  flush_error_ = error;
  return delete_files();
}

void Committer::retire(std::vector<LiveSegment> gone) {
  std::erase_if(retired_, [](const auto& file) { return file.expired(); });
  for (const LiveSegment& segment : gone) {
    shared_.unused.add(store::file_name(store::FileKind::kSegment, segment.entry.number));
    for (const auto& [field, number] : segment.entry.graphs) shared_.unused.add(store::file_name(store::FileKind::kGraph, number));
    retired_.push_back(segment.file->in_use());
  }
}

Status Committer::delete_files() {
  const Status done = delete_unused(shared_);
  const bool refused = shared_.unused.any_free(*shared_.held);
  delete_wait_ms_ = refused ? std::min(std::max(2 * delete_wait_ms_, kRetryAfterMs), kLongestDeleteWaitMs) : 0;
  delete_again_ms_ = shared_.env.clock.steady_ms() + std::max(delete_wait_ms_, kRetryAfterMs);
  return done;
}

bool Committer::can_delete_files() const {
  if (shared_.health.read_only() || VW_PLANT("engine.no_step_for_old_files")) return false;
  return shared_.env.clock.steady_ms() >= delete_again_ms_ && shared_.unused.any_free(*shared_.held);
}

}  // namespace vw
