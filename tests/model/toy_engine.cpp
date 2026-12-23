// The files, the opening and the background work of the toy engine.
#include "model/toy_engine.h"

#include <algorithm>
#include <mutex>

namespace vw {

using toy::Collection;
using toy::State;

namespace {

std::mutex open_mutex;  // protects open_folders
std::map<std::pair<const Fs*, std::string>, std::weak_ptr<Database>>& open_folders() {
  static std::map<std::pair<const Fs*, std::string>, std::weak_ptr<Database>> table;
  return table;
}

Result<Bytes> read_all(Fs& fs, const std::string& path) {
  VW_ASSIGN(auto file, fs.open_read(path));
  VW_ASSIGN(const uint64_t size, file->size());
  Bytes bytes(size);
  VW_TRY(read_exact(*file, 0, bytes));
  return bytes;
}

bool contains(const std::vector<std::string>& names, const std::string& name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

}  // namespace

Status Database::Impl::writable() const {
  VW_TRY(usable());
  return read_only.empty() ? Status() : Status(Code::kReadOnly, read_only);
}

Status Database::Impl::fill(File& file, const Bytes& bytes) {
  const size_t half = bytes.size() / 2;
  const ByteSpan all(bytes);
  VW_TRY(file.write_at(0, all.first(half)));
  return file.write_at(half, all.subspan(half));
}

Status Database::Impl::stop_writing(const Status& cause) {
  if (VW_PLANT("model.goes_on_after_failed_sync")) return {};
  read_only = cause.message();
  return {Code::kOutcomeUnknown, cause.message()};
}

Status Database::Impl::save(const State& next, Durability level, const std::string& target) {
  const bool os = level == Durability::kOs;
  const std::string temporary = join_path(target, os ? "os.tmp" : "state.tmp");
  const std::string final_name = join_path(target, os ? "state.os" : "state");
  const bool copy = target != folder && !VW_PLANT("model.backup_failure_stops");  // it says nothing about our files
  const auto stop = [&](const Status& cause) { return copy ? cause : stop_writing(cause); };
  const auto give_up = [&](const Status& cause) {  // nothing has changed yet
    const Status removed = env.fs.remove(temporary);
    if (!removed.ok() && VW_PLANT("model.failed_remove_stops")) read_only = removed.message();
    if (VW_PLANT("model.full_disk_stops") && cause.code() == Code::kResourceExhausted) read_only = "full";
    return cause;
  };
  const Result<std::unique_ptr<File>> file = env.fs.create_or_replace(temporary);
  if (!file.ok()) {
    const bool full = file.status().code() == Code::kResourceExhausted;
    if (!full && !os && !copy && !VW_PLANT("model.goes_on_after_failed_create")) read_only = file.status().message();
    return give_up(file.status());
  }
  if (const Status written = fill(*file.value(), toy::write_state(next)); !written.ok()) return give_up(written);
  const auto sync_file = [&]() -> Status {
    return os || VW_PLANT("model.no_sync") ? Status() : file.value()->sync(SyncKind::kFull);
  };
  const bool late_sync = VW_PLANT("model.rename_before_sync");
  if (!late_sync) {
    if (const Status synced = sync_file(); !synced.ok()) return stop(synced);
  }
  if (const Status renamed = env.fs.rename(temporary, final_name); !renamed.ok()) {
    const bool full = renamed.code() == Code::kResourceExhausted && !VW_PLANT("model.full_disk_is_unknown");
    return full ? give_up(renamed) : stop(renamed);
  }
  if (os || VW_PLANT("model.no_folder_sync")) return {};
  if (const Status synced = env.fs.sync_folder(target); !synced.ok()) {
    if (!VW_PLANT("model.unknown_called_failed")) return stop(synced);
    read_only = synced.message();
    return synced;
  }
  if (late_sync) {
    if (const Status synced = sync_file(); !synced.ok()) return stop(synced);
  }
  return {};
}

Status Database::Impl::commit(State next, Durability level, bool deletes) {
  if (waiting() >= 2 && !VW_PLANT("model.accepts_with_two_waiting")) {
    return {Code::kResourceExhausted, "two memtables wait for a flush"};
  }
  const uint64_t size = toy::write_state(next).size();
  VW_ASSIGN(const uint64_t free, env.fs.free_space(folder));
  if (free < (deletes ? options.min_free_for_deletes : options.min_free_disk) + size) {
    return {Code::kResourceExhausted, "the disk is almost full"};
  }
  if (!deletes && size > options.memory_budget) return {Code::kResourceExhausted, "the memory budget is full"};
  const bool again = state.epoch > 2 && VW_PLANT("model.seq_again");
  next.seq = state.seq + (again ? 0 : 1);
  if (VW_PLANT("model.answer_before_write")) {
    if (!late.empty()) {
      VW_ASSIGN(auto file, env.fs.create_or_replace(path("state.os")));
      VW_TRY(fill(*file, late));
    }
    late = toy::write_state(next);
  } else {
    VW_TRY(save(next, level, folder));
  }
  state = std::move(next);
  if (level == Durability::kDisk || VW_PLANT("model.os_called_durable")) durable_seq = state.seq;
  return {};
}

Status Database::Impl::sync_now() {
  if (durable_seq == state.seq) return {};
  VW_TRY(save(state, Durability::kDisk, folder));
  durable_seq = state.seq;
  return {};
}

Status Database::Impl::nothing_changed(Durability level) {
  if (level != Durability::kDisk || VW_PLANT("model.no_change_not_synced")) return {};
  return sync_now();
}

Status Database::Impl::finish_purge() {
  merge_built = false;  // it stays wanted until it is done
  VW_TRY(save(state, Durability::kDisk, folder));
  durable_seq = state.seq;
  // Only now is state.os not needed any more. It can hold rows that were deleted since, and so can
  // the files that a full disk refused to remove.
  VW_ASSIGN(const std::vector<std::string> names, env.fs.list(folder));
  for (const char* name : {"state.os", "os.tmp", "state.tmp"}) {
    if (!contains(names, name)) continue;
    if (VW_PLANT("model.purge_leaves_a_file") && std::string(name) == "state.os") continue;
    const Status removed = env.fs.remove(path(name));
    if (!removed.ok() && VW_PLANT("model.failed_remove_stops")) read_only = removed.message();
    if (!removed.ok() && !VW_PLANT("model.purge_ignores_an_error")) return removed;
  }
  merge_wanted = false;
  if (const Status synced = env.fs.sync_folder(folder); !synced.ok()) return stop_writing(synced);
  if (purge_target <= state.purged_seq) return {};
  State next = state;
  next.purged_seq = purge_target;
  VW_TRY(save(next, Durability::kDisk, folder));
  state = std::move(next);
  return {};
}

WriteResult Database::Impl::answer(Durability level) const {
  WriteResult result;
  result.seq = state.seq;
  result.epoch = VW_PLANT("model.no_epoch_in_answer") ? 0 : state.epoch;
  result.durability = durable_seq == state.seq ? Durability::kDisk : level;
  return result;
}

Result<Collection*> Database::Impl::find(State& in, const std::string& name) const {
  const auto it = in.collections.find(name);
  if (it == in.collections.end()) return Status(Code::kNotFound, "no collection " + name);
  return &it->second;
}

Status Database::Impl::open() {
  VW_TRY(env.fs.create_folder(folder));
  // An empty note only looks and creates no LOCK file (src/fs/fs.h), so an owner always writes one.
  VW_ASSIGN(lock, env.fs.lock(folder, options.lock_note.empty() ? "toy engine" : options.lock_note));
  VW_ASSIGN(const std::vector<std::string> names, env.fs.list(folder));
  if (VW_PLANT("model.refuses_leftovers") && contains(names, "state.tmp")) return damaged("an unknown file");
  if (contains(names, "state")) {
    VW_ASSIGN(const Bytes bytes, read_all(env.fs, path("state")));
    VW_ASSIGN(state, toy::read_state(bytes));
  } else if (contains(names, "state.os")) {
    return damaged("the state file is missing");
  } else {
    const Status synced = env.fs.sync_folder(parent_folder(folder));
    if (!synced.ok() && !VW_PLANT("model.keeps_the_folder")) {  // the next sync would say ok, but the name is not safe
      lock.reset();
      for (const std::string& name : names) static_cast<void>(env.fs.remove(path(name)).ok());
      static_cast<void>(env.fs.remove_folder(folder).ok());
    }
    VW_TRY(synced);
  }
  if (contains(names, "state.os")) {
    const Result<Bytes> read = read_all(env.fs, path("state.os"));
    if (!read.ok() && !VW_PLANT("model.read_error_is_torn_end")) return read.status();
    const Bytes bytes = read.ok() ? read.value() : Bytes{};
    const Result<State> newer = toy::read_state(bytes);
    if (!newer.ok()) {
      recovery.dropped_file = "state.os";
      recovery.dropped_bytes = bytes.size();
    } else if (std::pair(newer.value().epoch, newer.value().seq) > std::pair(state.epoch, state.seq)) {
      recovery.replayed_requests = newer.value().seq - state.seq;
      state = newer.value();
    }
  }
  if (state.epoch == 0 || !VW_PLANT("model.same_epoch")) ++state.epoch;
  VW_TRY(save(state, Durability::kDisk, folder));
  recovery.removed_orphans = contains(names, "state.tmp") ? 1 : 0;
  for (const char* name : {"state.os", "os.tmp"}) {
    if (!contains(names, name)) continue;
    VW_TRY(env.fs.remove(path(name)));
    ++recovery.removed_orphans;
  }
  VW_TRY(env.fs.sync_folder(folder));
  durable_seq = flushed_seq = state.seq;
  return {};
}

Database::Database(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Database::~Database() { static_cast<void>(close().ok()); }

Result<std::shared_ptr<Database>> Database::open(Env& env, const std::string& folder, const Options& options) {
  std::lock_guard guard(open_mutex);
  std::weak_ptr<Database>& known = open_folders()[{&env.fs, folder}];
  if (auto running = known.lock(); running != nullptr && !running->impl_->closed) return running;
  auto impl = std::make_unique<Impl>(env, folder, options);
  VW_TRY(impl->open());
  std::shared_ptr<Database> database(new Database(std::move(impl)));  // the constructor is private
  known = database;
  return database;
}

Status Database::close() {
  if (impl_->closed) return {};
  const Status status = impl_->read_only.empty() ? impl_->sync_now() : impl_->writable();
  impl_->closed = true;
  impl_->lock.reset();
  return status;
}

Stats Database::stats() const {
  const Impl& in = *impl_;
  Stats stats;
  stats.read_only = !in.read_only.empty();
  stats.read_only_reason = in.read_only;
  stats.seq = in.state.seq;
  stats.durable_seq = in.durable_seq;
  stats.flushed_seq = in.flushed_seq;
  stats.purged_seq = in.state.purged_seq;
  stats.epoch = in.state.epoch;
  stats.memory_budget = in.options.memory_budget;
  stats.waiting_memtables = in.waiting();
  stats.recovery = in.recovery;
  for (const auto& [name, collection] : in.state.collections) {
    CollectionStats& entry = stats.collections[name];
    entry.spec = collection.spec;
    entry.rows = collection.rows.size();
    entry.segments = 1;
    for (const Row& row : collection.rows) {
      for (const auto& [field, vector] : row.vectors) ++entry.rows_with_vector[field];
    }
  }
  return stats;
}

Result<uint64_t> Database::flush() {
  VW_TRY(impl_->writable());
  VW_TRY(impl_->sync_now());
  impl_->flush_built = false;
  impl_->flushed_seq = impl_->state.seq;
  static uint64_t calls = 0;  // it lives longer than one database, so two runs differ
  if (VW_PLANT("model.not_repeatable") && ++calls % 3 == 0) VW_TRY(impl_->env.fs.sync_folder(impl_->folder));
  return impl_->flushed_seq;
}

Status Database::merge() {
  VW_TRY(impl_->writable());
  impl_->merge_wanted = impl_->options.manual;
  return {};
}

Result<uint64_t> Database::purge() {
  VW_ASSIGN(const uint64_t target, flush());
  impl_->purge_target = target;
  if (!impl_->options.manual) VW_TRY(impl_->finish_purge());
  impl_->merge_wanted = impl_->options.manual;
  return target;
}

Status Database::check() const {
  VW_TRY(impl_->usable());
  VW_ASSIGN(const Bytes bytes, read_all(impl_->env.fs, impl_->path("state")));
  if (VW_PLANT("model.check_writes")) VW_TRY(impl_->env.fs.sync_folder(impl_->folder));
  return toy::read_state(bytes).status();
}

Status Database::backup(const std::string& target_folder) {
  VW_TRY(impl_->writable());
  VW_TRY(impl_->sync_now());
  Fs& fs = impl_->env.fs;
  VW_TRY(fs.create_folder(target_folder));
  VW_ASSIGN(const std::vector<std::string> names, fs.list(target_folder));
  if (!names.empty()) return {Code::kAlreadyExists, "the target folder is not empty"};
  VW_TRY(fs.sync_folder(parent_folder(target_folder)));
  State copy = impl_->state;
  if (VW_PLANT("model.backup_misses_rows") && !copy.collections.empty()) copy.collections.begin()->second.rows.clear();
  return impl_->save(copy, Durability::kDisk, target_folder);
}

std::vector<Step> Database::possible_steps() const {
  const Impl& in = *impl_;
  std::vector<Step> steps;
  if (!in.options.manual || in.closed || !in.read_only.empty()) return steps;
  if (in.flush_built) steps.push_back(Step::kFlushPublish);
  if (!in.flush_built && in.state.seq - in.flushed_seq >= 4) steps.push_back(Step::kFlushBuild);
  if (in.merge_built) steps.push_back(Step::kMergePublish);
  if (in.merge_wanted && !in.merge_built) steps.push_back(Step::kMergeBuild);
  if (in.durable_seq < in.state.seq) {
    steps.push_back(Step::kLogSync);
    steps.push_back(Step::kSeal);
  }
  return steps;
}

Status Database::run_step(Step step) {
  const std::vector<Step> steps = possible_steps();
  if (std::find(steps.begin(), steps.end(), step) == steps.end()) return invalid("this step is not possible now");
  switch (step) {
    case Step::kFlushBuild: impl_->flush_built = true; return {};
    case Step::kFlushPublish: return flush().status();
    case Step::kMergeBuild: impl_->merge_built = true; return {};
    case Step::kMergePublish: return impl_->finish_purge();
    case Step::kLogSync:
    case Step::kSeal: return impl_->sync_now();
  }
  return {};
}

Result<SalvageReport> salvage(Env& env, const std::string& source, const std::string& target) {
  SalvageReport report;
  State best;
  for (const char* name : {"state", "state.os"}) {
    const Result<Bytes> bytes = read_all(env.fs, join_path(source, name));
    if (!bytes.ok()) continue;
    const Result<State> state = toy::read_state(bytes.value());
    if (!state.ok()) report.problems.push_back(join_path(source, name) + ": " + state.status().to_string());
    if (state.ok() && std::pair(state.value().epoch, state.value().seq) > std::pair(best.epoch, best.seq)) {
      best = state.value();
    }
  }
  for (const auto& [name, collection] : best.collections) report.rows += collection.rows.size();
  VW_ASSIGN(auto copy, Database::open(env, target, {}));
  VW_TRY(copy->close());
  VW_ASSIGN(auto file, env.fs.create_or_replace(join_path(target, "state")));
  VW_TRY(file->write_at(0, toy::write_state(best)));
  VW_TRY(file->sync(SyncKind::kFull));
  VW_TRY(env.fs.sync_folder(target));
  return report;
}

}  // namespace vw
