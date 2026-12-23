// The disk as the engine sees it.
// Promise 1: a file that cannot be created is no reason to stop. A create that fails has written
// nothing. After its name is surely gone, the error is kResourceExhausted, like for a full disk, and
// the callers go on and try again later. A typical cause is "too many open files".
// Promise 2: no name is changed in another folder. Open files stay the same when somebody moves the
// folder of the database, but names lead to whatever is at the path now. So each change of a name
// first asks whether our LOCK file is still there. If not, the engine only reads from then on. A segment
// opens its file again for each text, so this read asks too: the name can lead to a file of somebody else.
// Promise 3: no write and no sync begins after the engine has stopped writing, in no thread. So a worker
// that is in the middle of a file ends there.
// Design: docs/DESIGN.md sections 4 and 6.
#pragma once

#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "base/plant.h"
#include "engine/health.h"
#include "fs/fs.h"

namespace vw {

class EngineFs : public Fs {
 public:
  EngineFs(Fs& disk, Health& health) : disk_(disk), health_(health) {}

  // `lock` is the lock of the database folder. nullptr: nobody asks (before the lock, after a close).
  // After this call, nobody uses the lock before it any more.
  void watch(const FolderLock* lock) {
    std::lock_guard guard(mutex_);
    lock_ = lock;
  }
  // Whether our folder is still at its place. Only a question: the engine goes on as before.
  Status folder_status() const {
    std::shared_lock guard(mutex_);  // a search can ask while another thread closes the database
    return lock_ == nullptr ? Status() : lock_->still_here();
  }

  Result<std::unique_ptr<File>> create(const std::string& path) override {
    if (!VW_PLANT("engine.create_in_another_folder")) VW_TRY(still_here());
    return create_with([&] { return disk_.create(path); }, path);
  }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    if (!VW_PLANT("engine.create_in_another_folder")) VW_TRY(still_here());
    return create_with([&] { return disk_.create_or_replace(path); }, path);
  }
  Status rename(const std::string& from, const std::string& to) override {
    if (!VW_PLANT("engine.rename_in_another_folder")) VW_TRY(still_here());
    return disk_.rename(from, to);
  }
  Status remove(const std::string& path) override {
    if (!VW_PLANT("engine.remove_in_another_folder")) VW_TRY(still_here());
    return disk_.remove(path);
  }
  // A success for another folder would say that our names are safe.
  Status sync_folder(const std::string& folder) override {
    if (!VW_PLANT("engine.sync_of_another_folder")) VW_TRY(still_here());
    return disk_.sync_folder(folder);
  }
  // Each group of writes asks this first. So a write is refused too: it would go into a folder that
  // the user has put away.
  Result<uint64_t> free_space(const std::string& folder) override {
    if (!VW_PLANT("engine.write_to_a_moved_folder")) VW_TRY(still_here());
    return disk_.free_space(folder);
  }

  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    if (VW_PLANT("engine.read_from_another_folder")) return disk_.open_read(path);
    const Status here = still_here();
    return here.ok() ? disk_.open_read(path) : Status(Code::kIoError, here.message());
  }

  // These change nothing, or they run only during the open.
  Result<std::vector<std::string>> list(const std::string& folder) override { return disk_.list(folder); }
  Status create_folder(const std::string& folder) override { return disk_.create_folder(folder); }
  Status remove_folder(const std::string& folder) override { return disk_.remove_folder(folder); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    return disk_.lock(folder, note);
  }

 private:
  // A new file.
  class NewFile : public File {
   public:
    explicit NewFile(const Health& health) : health_(health) {}
    void set(std::unique_ptr<File> file) { file_ = std::move(file); }
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override { return file_->read_at(offset, out); }
    Status write_at(uint64_t offset, ByteSpan bytes) override {
      VW_TRY(may_write());
      return file_->write_at(offset, bytes);
    }
    Status sync(SyncKind kind) override {
      VW_TRY(may_write());
      return file_->sync(kind);
    }
    Result<uint64_t> size() override { return file_->size(); }

   private:
    Status may_write() const { return health_.read_only() && !VW_PLANT("engine.worker_writes_after_the_end") ? health_.error() : Status(); }
    const Health& health_;
    std::unique_ptr<File> file_;
  };

  template <typename Create>
  Result<std::unique_ptr<File>> create_with(const Create& create, const std::string& path) {
    auto out = std::make_unique<NewFile>(health_);  // it can fail, so it comes before the name exists
    VW_ASSIGN(auto file, or_nothing(create(), path));
    out->set(std::move(file));
    return std::unique_ptr<File>(std::move(out));
  }

  // Between this answer and the change after it, a small gap stays (docs/DESIGN.md section 15).
  Status still_here() {
    const Status answer = folder_status();
    if (answer.ok()) return {};
    health_.stop_writing(answer);
    return health_.error();
  }

  Result<std::unique_ptr<File>> or_nothing(Result<std::unique_ptr<File>> file, const std::string& path) {
    if (file.status().code() != Code::kIoError || VW_PLANT("engine.failed_create_ends_writing")) return file;
    // An empty log that stays could hide later groups. So the error keeps its code if the name may exist.
    const Status removed = remove(path);
    const bool gone = removed.ok() || removed.code() == Code::kNotFound || VW_PLANT("engine.failed_create_leaves_a_name");
    return gone ? Status(Code::kResourceExhausted, file.status().message()) : file.status();
  }

  Fs& disk_;
  Health& health_;
  mutable std::shared_mutex mutex_;  // protects lock_, and what it points to while somebody asks
  const FolderLock* lock_ = nullptr;
};

}  // namespace vw
