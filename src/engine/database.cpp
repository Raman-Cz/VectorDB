#include "engine/database.h"

#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <utility>

#include "engine/backup.h"
#include "engine/catalog.h"
#include "engine/check.h"
#include "engine/jobs.h"
#include "engine/recovery.h"
#include "engine/snapshot.h"
#include "engine/target_folder.h"

namespace vw {
namespace {

// The databases that are open in this process, so that a second open of a folder gives the first
// database. An entry stays until its folder is free again: another open waits for a close that
// runs at the same time.
class OpenFolders {
 public:
  using Key = std::pair<const Fs*, std::string>;
  static OpenFolders& instance() {
    static OpenFolders folders;
    return folders;
  }

  // The open database, or null: then the caller opens the folder and calls set() or remove().
  std::shared_ptr<Database> get_or_claim(const Key& key) {
    std::unique_lock lock(mutex_);
    while (true) {
      const auto it = entries_.find(key);
      // After a fork, the entries of the parent mean nothing here.
      if (it == entries_.end() || it->second.process != ::getpid()) break;
      if (auto database = it->second.database.lock()) return database;
      changed_.wait(lock);
    }
    entries_[key] = {{}, ::getpid()};
    return nullptr;
  }
  // A null pointer: nobody gets this database any more, but the folder is still in use.
  void set(const Key& key, const std::shared_ptr<Database>& database) {
    {
      std::lock_guard lock(mutex_);
      entries_[key].database = database;
    }
    changed_.notify_all();
  }
  void remove(const Key& key) {
    {
      std::lock_guard lock(mutex_);
      entries_.erase(key);
    }
    changed_.notify_all();
  }

 private:
  struct Entry {
    std::weak_ptr<Database> database;
    pid_t process = 0;
  };
  std::mutex mutex_;  // protects entries_
  std::condition_variable changed_;
  std::map<Key, Entry> entries_;
};

}  // namespace

class Database::Impl {
 public:
  Impl(Env& env, const std::string& folder, const Options& options) : shared(env, folder, options) {}

  bool forked() const { return ::getpid() != process; }
  // Every call starts here. After a fork the child has the memory of the parent, but not its
  // threads and not its lock, so it must not touch the files.
  Status usable() const {
    if (forked()) return invalid("this process is a fork of the owner of the database, and it cannot use it");
    if (closed) return invalid("the database is closed");
    return {};
  }
  std::shared_ptr<const Published> view() const { return jobs->view().get(); }
  Result<std::shared_ptr<const store::Schema>> schema(const std::string& collection) const {
    const auto now = view();
    VW_ASSIGN(const CollectionView* found, now->snapshot.collection(collection));
    return found->schema;
  }
  Result<uint64_t> seq_of(Call call) {
    VW_TRY(usable());
    VW_ASSIGN(const WriteResult result, jobs->write(std::move(call), Durability::kDisk));
    return result.seq;
  }

  const pid_t process = ::getpid();
  Shared shared;
  OpenFolders::Key key;
  std::unique_ptr<FolderLock> lock;
  RecoveryReport report;
  std::unique_ptr<Jobs> jobs;
  std::atomic<bool> closed{false};
};

Database::Database(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Database::~Database() {
  // In a forked child, the threads do not exist and the files belong to the parent. So the object
  // is left alone, together with its memory.
  if (impl_->forked()) {
    static_cast<void>(impl_.release());
    return;
  }
  static_cast<void>(close());
}

Result<std::shared_ptr<Database>> Database::open(Env& env, const std::string& folder, const Options& options) {
  if (folder.empty()) return invalid("the database needs a folder");
  const std::string path = without_last_slashes(folder);
  OpenFolders& folders = OpenFolders::instance();
  const OpenFolders::Key key{&env.fs, path};
  if (auto open_already = folders.get_or_claim(key)) return open_already;
  auto impl = std::make_unique<Impl>(env, path, options);
  impl->key = key;
  auto opened = open_folder(impl->shared);
  if (!opened.ok()) {
    const Status status = opened.status();
    folders.remove(key);
    return status;
  }
  impl->lock = std::move(opened->lock);
  impl->report = opened->report;
  impl->jobs = std::make_unique<Jobs>(impl->shared, std::move(opened->committer));
  // The constructor is private, and a class inside this function may use it.
  struct Opened : Database {
    explicit Opened(std::unique_ptr<Impl> parts) : Database(std::move(parts)) {}
  };
  const std::shared_ptr<Database> database = std::make_shared<Opened>(std::move(impl));
  folders.set(key, database);
  return database;
}

Status Database::close() {
  if (impl_->forked()) return impl_->usable();
  if (impl_->closed.exchange(true)) return {};
  OpenFolders::instance().set(impl_->key, nullptr);
  const Status status = impl_->jobs->stop();
  impl_->lock.reset();
  OpenFolders::instance().remove(impl_->key);
  return status;
}

// --- Changes ---

// A wrong request is refused here, before anybody looks at the state of the database. The committer
// checks it again.
Result<uint64_t> Database::create_collection(const CollectionSpec& spec) {
  VW_TRY(impl_->usable());
  VW_TRY(make_schema(spec, 1, 1).status());
  return impl_->seq_of(CreateCall{spec});
}
Result<uint64_t> Database::drop_collection(const std::string& name) { return impl_->seq_of(DropCall{name}); }
Result<uint64_t> Database::change_schema(const std::string& collection, const SchemaChange& change) {
  VW_TRY(impl_->usable());
  const auto view = impl_->view();
  VW_ASSIGN(const CollectionView* found, view->snapshot.collection(collection));
  VW_TRY(vw::change_schema(*found->schema, change, found->totals, view->snapshot.seq + 1).status());
  return impl_->seq_of(ChangeCall{collection, change});
}

Result<WriteResult> Database::put(const std::string& collection, std::vector<Row> rows, Durability durability) {
  VW_TRY(impl_->usable());
  VW_ASSIGN(const auto schema, impl_->schema(collection));
  VW_ASSIGN(PutCall call, make_put(*schema, std::move(rows)));
  return impl_->jobs->write(std::move(call), durability);
}

Result<WriteResult> Database::set(const std::string& collection, std::vector<RowChange> changes, Durability durability) {
  VW_TRY(impl_->usable());
  VW_ASSIGN(const auto schema, impl_->schema(collection));
  VW_ASSIGN(SetCall call, make_set(*schema, std::move(changes)));
  return impl_->jobs->write(std::move(call), durability);
}

Result<WriteResult> Database::remove(const std::string& collection, const std::vector<std::string>& ids, Durability durability) {
  VW_TRY(impl_->usable());
  VW_ASSIGN(RemoveCall call, make_remove(collection, ids));
  return impl_->jobs->write(std::move(call), durability);
}

Result<WriteResult> Database::remove_where(const std::string& collection, const filter::Filter& filter, Durability durability) {
  VW_TRY(impl_->usable());
  VW_TRY(filter::check_filter(filter));
  return impl_->jobs->write(RemoveWhereCall{collection, filter}, durability);
}

// --- Questions ---

Result<uint64_t> Database::count_where(const std::string& collection, const filter::Filter& filter) const {
  VW_TRY(impl_->usable());
  const auto view = impl_->view();
  VW_ASSIGN(const CollectionView* found, view->snapshot.collection(collection));
  VW_ASSIGN(const std::vector<RowPlace> places, rows_that_match(*found, view->snapshot.seq, filter));
  return static_cast<uint64_t>(places.size());
}

Result<GetResult> Database::get(const std::string& collection, const std::vector<std::string>& ids, Include include) const {
  return get(collection, ids, include, TakeRow());
}
Result<ListResult> Database::list(const std::string& collection, const ListRequest& request) const {
  return list(collection, request, TakeRow());
}
Result<SearchResponse> Database::search(const std::string& collection, const SearchRequest& request) const {
  return search(collection, request, TakeHit());
}

Result<GetResult> Database::get(const std::string& collection, const std::vector<std::string>& ids, Include include,
                                const TakeRow& take) const {
  VW_TRY(impl_->usable());
  const auto view = impl_->view();
  return get_rows(view->snapshot, collection, ids, include, take);
}

Result<ListResult> Database::list(const std::string& collection, const ListRequest& request, const TakeRow& take) const {
  VW_TRY(impl_->usable());
  const auto view = impl_->view();
  return list_rows(view->snapshot, collection, request, take);
}

Result<SearchResponse> Database::search(const std::string& collection, const SearchRequest& request, const TakeHit& take) const {
  VW_TRY(impl_->usable());
  const auto view = impl_->view();
  return search_rows(view->snapshot, collection, request, impl_->shared.env.clock, take);
}

Stats Database::stats() const {
  Stats out;
  if (!impl_->usable().ok()) {
    out.closed = true;
    out.read_only = true;
    out.read_only_reason = impl_->usable().message();
    return out;
  }
  const View& numbers = impl_->jobs->view();
  const auto view = numbers.get();
  out.read_only = impl_->shared.health.read_only();
  out.read_only_reason = impl_->shared.health.reason();
  out.seq = view->snapshot.seq;
  out.durable_seq = numbers.durable_seq;
  out.flushed_seq = numbers.flushed_seq;
  out.purged_seq = numbers.purged_seq;
  out.waiting_memtables = numbers.waiting_memtables;
  out.epoch = impl_->jobs->epoch();
  out.job_error = impl_->jobs->job_error();
  out.old_files = impl_->shared.unused.size();
  out.memory_used = impl_->shared.budget->used();
  out.memory_budget = impl_->shared.budget->limit();
  out.recovery = impl_->report;
  for (const auto& [name, collection] : view->snapshot.collections) {
    CollectionStats& stats = out.collections[name];
    const SegmentNumbers& segments = view->segments.at(name);
    stats.spec = spec_of(*collection->schema);
    stats.rows = collection->totals.rows;
    stats.deleted_rows = segments.deleted_rows;
    stats.segments = segments.segments;
    stats.graphs = segments.graphs;
    stats.untrusted_graphs = segments.untrusted_graphs;
    for (const store::VectorField& field : collection->schema->vectors) {
      const auto count = collection->totals.vectors.find(field.id);
      stats.rows_with_vector[field.name] = count == collection->totals.vectors.end() ? 0 : count->second;
    }
  }
  return out;
}

// --- Work in the background ---

Result<uint64_t> Database::flush() {
  VW_TRY(impl_->usable());
  return impl_->jobs->flush();
}
std::vector<Step> Database::possible_steps() const {
  return impl_->usable().ok() ? impl_->jobs->possible_steps() : std::vector<Step>{};
}
Status Database::run_step(Step step) {
  VW_TRY(impl_->usable());
  if (!impl_->shared.options.manual) return invalid("run_step needs manual mode");
  return impl_->jobs->run_step(step);
}

Status Database::merge() {
  VW_TRY(impl_->usable());
  return impl_->jobs->merge();
}
Result<uint64_t> Database::purge() {
  VW_TRY(impl_->usable());
  return impl_->jobs->purge();
}
Status Database::check() const {
  VW_TRY(impl_->usable());
  VW_ASSIGN(const auto hold, impl_->jobs->hold_files(HoldLog::kAsItIs));
  return check_files(impl_->shared, *hold);
}
Status Database::backup(const std::string& target_folder) {
  VW_TRY(impl_->usable());
  VW_ASSIGN(auto hold, impl_->jobs->hold_files());
  return backup_files(impl_->shared, std::move(hold), target_folder);
}

}  // namespace vw
