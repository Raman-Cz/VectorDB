// What the committer and the workers of one database share.
// Promise: everything here is safe for several threads at once.
// Design: docs/DESIGN.md sections 4 (failure) and 6 (file numbers).
#pragma once

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "base/budget.h"
#include "base/checksum.h"
#include "base/plant.h"
#include "base/thread_pool.h"
#include "engine/engine_fs.h"
#include "engine/file_hold.h"
#include "engine/health.h"
#include "engine/types.h"
#include "fs/fs.h"
#include "store/container.h"

namespace vw {

// Files that the manifest does not name any more. A name stays here until its file is gone. That does
// no harm: the next open deletes such files too. Three things can make a file stay:
// - A search with an old snapshot, or a job, still uses the segment. It opens the file again for each
//   text, so the file needs its name. A segment that is in no snapshot can never come back into one,
//   so nobody can begin to use the file later.
// - A FileHold protects it.
// - The disk refuses to delete it, for example because it is full.
class UnusedFiles {
 public:
  // `user` is alive as long as somebody can still open the file. Without one, nobody can.
  // Without memory, the name is lost. That does no harm either: a purge finds the file in the folder.
  void add(std::string name, std::weak_ptr<const void> user = {}) noexcept {
    std::lock_guard guard(mutex_);
    try {
      files_.push_back({std::move(name), std::move(user)});
    } catch (const std::exception&) {
      VW_PROBE("engine.unused_name_lost");
    }
  }
  // The files that may be deleted now.
  std::vector<std::string> free_names(const HeldNames& held) const {
    std::lock_guard guard(mutex_);
    std::vector<std::string> names;
    for (const File& file : files_) {
      if (!file.in_use(held)) names.push_back(file.name);
    }
    return names;
  }
  bool contains(const std::string& name) const {
    std::lock_guard guard(mutex_);
    return std::ranges::any_of(files_, [&](const File& file) { return file.name == name; });
  }
  void forget(const std::string& name) {
    std::lock_guard guard(mutex_);
    std::erase_if(files_, [&](const File& file) { return file.name == name; });
  }
  bool empty() const { return size() == 0; }
  uint64_t size() const {
    std::lock_guard guard(mutex_);
    return files_.size();
  }
  bool any_in_use(const HeldNames& held) const {
    std::lock_guard guard(mutex_);
    return std::ranges::any_of(files_, [&](const File& file) { return file.in_use(held); });
  }
  bool any_free(const HeldNames& held) const {
    std::lock_guard guard(mutex_);
    return std::ranges::any_of(files_, [&](const File& file) { return !file.in_use(held); });
  }

 private:
  struct File {
    std::string name;
    std::weak_ptr<const void> user;
    bool in_use(const HeldNames& held) const {
      return (!user.expired() && !VW_PLANT("engine.file_deleted_under_a_search")) ||
             (held.contains(name) && !VW_PLANT("engine.hold_ignored"));
    }
  };
  mutable std::mutex mutex_;  // protects files_
  std::vector<File> files_;
};

struct Shared {
  // `the_budget` is null for a database of its own. The check of a copy uses the one of its source.
  Shared(Env& the_env, std::string the_folder, const Options& the_options, std::shared_ptr<MemoryBudget> the_budget = nullptr)
      : outside(the_env), files(the_env.fs, health), env{files, the_env.clock, the_env.random},
        folder(std::move(the_folder)), options(the_options),
        budget(the_budget != nullptr ? std::move(the_budget) : std::make_shared<MemoryBudget>(the_options.memory_budget)),
        pool(the_options.manual ? 0 : the_options.workers) {}

  // A number is never used twice, also not after the file with it was deleted: a power cut can
  // bring the deleted name back.
  uint64_t take_file_number() { return next_file.fetch_add(1); }

  // Merges do not make larger ones.
  uint64_t max_segment_bytes() const { return std::min(options.max_segment_bytes, options.memory_budget / 5); }

  // Memory that must stay free when a put or a set is accepted: one merge of the largest size, and
  // some space for deletes.
  uint64_t kept_free() const {
    return max_segment_bytes() + options.memory_budget / 64;
  }

  Env& outside;  // as the caller gave it, for a second database in another folder
  EngineFs files;
  Env env;       // the same with `files`: a failed create is like a full disk
  const std::string folder;
  const Options options;
  const std::shared_ptr<MemoryBudget> budget;  // shared, because a row source can outlive this object
  std::mutex over_budget;                      // held by the one request that may go over the budget
  ThreadPool pool;
  HashKey key{};                               // random at each open; it spreads ids and words
  store::Id16 database_id{};
  std::atomic<uint64_t> next_file{1};
  Health health;
  UnusedFiles unused;
  const std::shared_ptr<HeldNames> held = std::make_shared<HeldNames>();  // a hold can outlive this object
  HeldNames in_flush;  // files of a flush that is neither published nor given up
};

}  // namespace vw
