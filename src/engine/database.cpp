#include "engine/database.h"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include "engine/backup.h"
#include "base/plant.h"
#include "engine/catalog.h"
#include "engine/check.h"
#include "engine/jobs.h"
#include "engine/no_throw.h"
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

  // The open database, or null: then the folder belongs to the caller, who needs a Claim for it.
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
  // Both happen in one step, so an open never gives a database that is closed. The folder is still in
  // use then, and an open waits for remove(). False: somebody else has closed it before.
  bool close(const Key& key, std::atomic<bool>& closed) {
    if (VW_PLANT("engine.close_in_two_steps") && !closed.exchange(true)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      closed = false;
    }
    std::lock_guard lock(mutex_);
    if (closed.exchange(true)) return false;
    if (const auto it = entries_.find(key); it != entries_.end()) it->second.database.reset();
    return true;
  }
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

// Gives the folder back when the open does not reach its end, also after an exception. Otherwise the
// next open of this folder would wait for ever.
class Claim {
 public:
  explicit Claim(const OpenFolders::Key& key) : key_(key) {}
  Claim(const Claim&) = delete;
  Claim& operator=(const Claim&) = delete;
  ~Claim() {
    if (!finished_ && !VW_PLANT("engine.failed_open_keeps_the_folder")) OpenFolders::instance().remove(key_);
  }
  void finish(const std::shared_ptr<Database>& database) {
    OpenFolders::instance().set(key_, database);
    finished_ = true;
  }

 private:
  const OpenFolders::Key& key_;
  bool finished_ = false;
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

  void fill(Stats& out) const;

  const pid_t process = ::getpid();
  Shared shared;
  OpenFolders::Key key;
  std::unique_ptr<FolderLock> lock;
  RecoveryReport report;
  std::unique_ptr<Jobs> jobs;
  std::atomic<bool> closed{false};
};

void Database::Impl::fill(Stats& out) const {
  const View& numbers = jobs->view();
  // These three never pass the seq. So they are read before it, because all of them can rise meanwhile.
  out.durable_seq = numbers.durable_seq;
  out.flushed_seq = numbers.flushed_seq;
  out.purged_seq = numbers.purged_seq;
  const auto view = numbers.get();
  out.read_only = shared.health.read_only();
  out.read_only_reason = shared.health.reason();
  out.seq = view->snapshot.seq;
  out.waiting_memtables = numbers.waiting_memtables;
  out.epoch = jobs->epoch();
  out.job_error = jobs->job_error();
  jobs->fill_purge(out);
  out.old_files = shared.unused.size();
  out.memory_used = shared.budget->used();
  out.memory_budget = shared.budget->limit();
  out.recovery = report;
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
}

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

namespace {

// Values with which no put could ever work.
Status check_options(const Options& options) {
  if (VW_PLANT("engine.any_options")) return {};
  if (options.flush_bytes == 0) return invalid("the option flush_bytes is 0, so every memtable would be full from the start");
  if (options.log_flush_bytes == 0) return invalid("the option log_flush_bytes is 0, so every log would be full from the start");
  if (options.max_segment_rows == 0) return invalid("the option max_segment_rows is 0, so no segment could hold a row");
  if (options.memory_budget < kSmallestBudget) {
    return invalid("the memory budget of " + std::to_string(options.memory_budget) + " bytes is too small. The smallest one is " + std::to_string(kSmallestBudget));
  }
  return {};
}

}  // namespace

Result<std::shared_ptr<Database>> Database::open(Env& env, const std::string& folder, const Options& options) {
  // The constructor is private, and a class inside this function may use it.
  struct Opened : Database {
    explicit Opened(std::unique_ptr<Impl> parts) : Database(std::move(parts)) {}
  };
  return no_throw([&]() -> Result<std::shared_ptr<Database>> {
    if (folder.empty()) return invalid("the database needs a folder");
    VW_TRY(check_options(options));
    VW_ASSIGN(const std::string path, env.fs.full_path(without_last_slashes(folder)));
    const OpenFolders::Key key{&env.fs, path};
    if (auto open_already = OpenFolders::instance().get_or_claim(key)) return open_already;
    Claim claim(key);  // before `impl`, so the lock of the folder is free before the claim ends
    auto impl = std::make_unique<Impl>(env, path, options);
    impl->key = key;
    VW_ASSIGN(auto opened, open_folder(impl->shared));
    impl->lock = std::move(opened.lock);
    impl->report = opened.report;
    impl->jobs = std::make_unique<Jobs>(impl->shared, std::move(opened.committer));
    impl->jobs->start();
    const std::shared_ptr<Database> database = std::make_shared<Opened>(std::move(impl));
    claim.finish(database);
    return database;
  });
}

Status Database::close() {
  if (impl_->forked()) return impl_->usable();
  if (!OpenFolders::instance().close(impl_->key, impl_->closed)) return {};
  const Status status = no_throw([&] { return impl_->jobs->stop(); });
  impl_->shared.files.watch(nullptr);
  impl_->lock.reset();
  OpenFolders::instance().remove(impl_->key);
  return status;
}

// --- Changes ---

// A wrong request is refused here, before anybody looks at the state of the database. The committer
// checks it again.
Result<uint64_t> Database::create_collection(const CollectionSpec& spec) {
  return no_throw([&]() -> Result<uint64_t> {
    VW_TRY(impl_->usable());
    VW_TRY(make_schema(spec, 1, 1).status());
    return impl_->seq_of(CreateCall{spec});
  });
}
Result<uint64_t> Database::drop_collection(const std::string& name) {
  return no_throw([&]() -> Result<uint64_t> {
    return impl_->seq_of(DropCall{name});
  });
}
Result<uint64_t> Database::change_schema(const std::string& collection, const SchemaChange& change) {
  return no_throw([&]() -> Result<uint64_t> {
    VW_TRY(impl_->usable());
    const auto view = impl_->view();
    VW_ASSIGN(const CollectionView* found, view->snapshot.collection(collection));
    VW_TRY(vw::change_schema(*found->schema, change, found->totals, view->snapshot.seq + 1).status());
    return impl_->seq_of(ChangeCall{collection, change});
  });
}

Result<WriteResult> Database::put(const std::string& collection, std::vector<Row> rows, Durability durability) {
  return no_throw([&]() -> Result<WriteResult> {
    VW_TRY(impl_->usable());
    VW_ASSIGN(const auto schema, impl_->schema(collection));
    RequestMemory memory(impl_->shared);  // until the answer
    VW_ASSIGN(PutCall call, make_put(*schema, std::move(rows), memory));
    return impl_->jobs->write(std::move(call), durability);
  });
}

Result<WriteResult> Database::set(const std::string& collection, std::vector<RowChange> changes, Durability durability) {
  return no_throw([&]() -> Result<WriteResult> {
    VW_TRY(impl_->usable());
    VW_ASSIGN(const auto schema, impl_->schema(collection));
    RequestMemory memory(impl_->shared);  // until the answer
    VW_ASSIGN(SetCall call, make_set(*schema, std::move(changes), memory));
    return impl_->jobs->write(std::move(call), durability);
  });
}

Result<WriteResult> Database::remove(const std::string& collection, const std::vector<std::string>& ids, Durability durability) {
  return no_throw([&]() -> Result<WriteResult> {
    VW_TRY(impl_->usable());
    VW_ASSIGN(RemoveCall call, make_remove(collection, ids));
    return impl_->jobs->write(std::move(call), durability);
  });
}

Result<WriteResult> Database::remove_where(const std::string& collection, const filter::Filter& filter, Durability durability) {
  return no_throw([&]() -> Result<WriteResult> {
    VW_TRY(impl_->usable());
    VW_TRY(filter::check_filter(filter));
    return impl_->jobs->write(RemoveWhereCall{collection, filter}, durability);
  });
}

// --- Questions ---

Result<uint64_t> Database::count_where(const std::string& collection, const filter::Filter& filter) const {
  return no_throw([&]() -> Result<uint64_t> {
    VW_TRY(impl_->usable());
    const auto view = impl_->view();
    VW_ASSIGN(const CollectionView* found, view->snapshot.collection(collection));
    VW_ASSIGN(const std::vector<RowPlace> places, rows_that_match(*found, view->snapshot.seq, filter));
    return static_cast<uint64_t>(places.size());
  });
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
  return no_throw([&]() -> Result<GetResult> {
    VW_TRY(impl_->usable());
    const auto view = impl_->view();
    return get_rows(view->snapshot, collection, ids, include, take);
  });
}

Result<ListResult> Database::list(const std::string& collection, const ListRequest& request, const TakeRow& take) const {
  return no_throw([&]() -> Result<ListResult> {
    VW_TRY(impl_->usable());
    const auto view = impl_->view();
    return list_rows(view->snapshot, collection, request, take);
  });
}

Result<SearchResponse> Database::search(const std::string& collection, const SearchRequest& request, const TakeHit& take) const {
  return no_throw([&]() -> Result<SearchResponse> {
    VW_TRY(impl_->usable());
    const auto view = impl_->view();
    return search_rows(view->snapshot, collection, request, impl_->shared.env.clock, take);
  });
}

Status Database::folder_status() const {
  return no_throw([&]() -> Status {
    VW_TRY(impl_->usable());
    return impl_->shared.files.folder_status();
  });
}

Stats Database::stats() const {
  Stats out;
  const Status told = no_throw([&]() -> Status {
    if (const Status usable = impl_->usable(); !usable.ok()) {
      out.error = usable;
      out.read_only = true;
      out.read_only_reason = usable.message();
    } else {
      impl_->fill(out);
    }
    return {};
  });
  if (told.ok()) return out;
  Stats empty;
  empty.read_only = impl_->shared.health.read_only();
  empty.error = told;
  return empty;
}

// --- Work in the background ---

Result<uint64_t> Database::flush() {
  return no_throw([&]() -> Result<uint64_t> {
    VW_TRY(impl_->usable());
    return impl_->jobs->flush();
  });
}
std::vector<Step> Database::possible_steps() const {
  auto steps = no_throw([&]() -> Result<std::vector<Step>> {
    VW_TRY(impl_->usable());
    return impl_->jobs->possible_steps();
  });
  return steps.ok() ? std::move(steps).value() : std::vector<Step>{};
}
Status Database::run_step(Step step) {
  return no_throw([&]() -> Status {
    VW_TRY(impl_->usable());
    if (!impl_->shared.options.manual) return invalid("run_step needs manual mode");
    return impl_->jobs->run_step(step);
  });
}

Status Database::merge() {
  return no_throw([&]() -> Status {
    VW_TRY(impl_->usable());
    return impl_->jobs->merge();
  });
}
Result<uint64_t> Database::purge() {
  return no_throw([&]() -> Result<uint64_t> {
    VW_TRY(impl_->usable());
    return impl_->jobs->purge();
  });
}
Status Database::check() const {
  return no_throw([&]() -> Status {
    VW_TRY(impl_->usable());
    VW_ASSIGN(const auto hold, impl_->jobs->hold_files(HoldLog::kAsItIs));
    VW_TRY(check_files(impl_->shared, *hold));
    return check_ids(impl_->shared, impl_->view()->snapshot);
  });
}
Status Database::backup(const std::string& target_folder) {
  return no_throw([&]() -> Status {
    VW_TRY(impl_->usable());
    VW_ASSIGN(auto hold, impl_->jobs->hold_files());
    return backup_files(impl_->shared, std::move(hold), target_folder);
  });
}

}  // namespace vw
