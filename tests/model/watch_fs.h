// Stands between the engine and the simulated disk. It writes down every operation with its
// result, and every read that failed. It can aim a fault at "the third sync from now", which SimFs
// alone cannot.
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "fs/sim_fs.h"

namespace vw::model {

enum class Verb { kCreate, kWrite, kSync, kRename, kRemove, kCreateFolder, kRemoveFolder, kSyncFolder, kLock, kRead };

struct DiskEvent {
  uint64_t number = 0;  // the operation number of SimFs
  Verb verb = Verb::kCreate;
  std::string path;     // for a rename: the new name
  uint64_t offset = 0;
  uint64_t size = 0;
  Code result = Code::kOk;
  bool stopped = false;  // the machine stopped during this operation
};
std::string describe(const DiskEvent& event);

class WatchFs final : public Fs {
 public:
  explicit WatchFs(SimFs& disk) : disk_(disk) {}

  // The change, sync or read that comes after `skip` others of its kind fails once. A change is a
  // create, write, rename, remove or lock.
  void fail_change_after(uint64_t skip);
  void fail_sync_after(uint64_t skip);
  void fail_read_after(uint64_t skip);  // also a list, a size or a question for the free space
  // The disk is full from that change on, although free_space() said otherwise before.
  void fill_at_change_after(uint64_t skip);
  void set_free(uint64_t bytes);  // the disk has this much space from now on
  void empty_disk();              // ends every kind of full disk
  void disarm();
  void pause(bool paused);  // the checker itself reads now, so no fault may hit
  bool full() const;
  // The highest free space that the engine was told since the last question. Empty: it did not ask.
  std::optional<uint64_t> take_free_answer();

  // The engine's threads may add events at any time, so a caller gets copies.
  size_t event_count() const;
  std::vector<DiskEvent> events_since(size_t first) const;
  bool failed_since(size_t first) const;   // something after the first `first` events had an error
  bool changed_since(size_t first) const;  // something other than LOCK was changed

  Result<std::unique_ptr<File>> create(const std::string& path) override;
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override;
  Result<std::unique_ptr<File>> open_read(const std::string& path) override;
  Status rename(const std::string& from, const std::string& to) override;
  Status remove(const std::string& path) override;
  Result<std::vector<std::string>> list(const std::string& folder) override;
  Status create_folder(const std::string& folder) override;
  Status remove_folder(const std::string& folder) override;
  Status sync_folder(const std::string& folder) override;
  Result<uint64_t> free_space(const std::string& folder) override;
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override;

 private:
  friend class WatchFile;
  struct Aim {
    bool armed = false;
    uint64_t skip = 0;
    bool hits();  // counts one operation
  };
  template <class Call>
  auto record(DiskEvent event, Call call);
  template <class Call>
  auto look(const std::string& path, Call call);
  Result<std::unique_ptr<File>> wrap(Result<std::unique_ptr<File>> file, const std::string& path);
  uint64_t used_bytes() const;

  SimFs& disk_;
  mutable std::recursive_mutex mutex_;  // protects every member below
  std::vector<DiskEvent> events_;
  Aim change_fails_;
  Aim sync_fails_;
  Aim read_fails_;
  Aim disk_fills_;
  bool paused_ = false;
  bool full_ = false;
  std::optional<uint64_t> free_answer_;
};

// A clock that stands still, unless a test lets each question about the time cost time.
class TestClock final : public Clock {
 public:
  uint64_t wall_ms() override { return static_cast<uint64_t>(static_cast<int64_t>(steady_ms()) + (wall_ += drift_)); }
  uint64_t steady_ms() override { return now_ += cost_; }
  void advance(uint64_t ms) { now_ += ms; }
  void jump_wall(int64_t ms) { wall_ += ms; }
  uint64_t passed_since(uint64_t start) const { return now_ - start; }
  uint64_t now() const { return now_; }
  // `drift`: somebody turns the wall clock at each question, and only the steady clock is right.
  void set_cost(uint64_t ms, int64_t drift) {
    cost_ = ms;
    drift_ = drift;
  }

 private:
  std::atomic<uint64_t> now_{5'000'000};
  std::atomic<int64_t> wall_{1'800'000'000'000};  // how far the wall clock is ahead
  std::atomic<uint64_t> cost_{0};
  std::atomic<int64_t> drift_{0};
};

}  // namespace vw::model
