// Stands between the engine and the simulated disk. It writes down every operation with its
// result, and it can aim a fault at "the third sync from now", which SimFs alone cannot.
#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "fs/sim_fs.h"

namespace vw::model {

enum class Verb { kCreate, kWrite, kSync, kRename, kRemove, kCreateFolder, kSyncFolder };

struct DiskEvent {
  uint64_t number = 0;  // the operation number of SimFs
  Verb verb = Verb::kCreate;
  std::string path;     // for a rename: the new name
  uint64_t offset = 0;
  uint64_t size = 0;
  Code result = Code::kOk;
};
std::string describe(const DiskEvent& event);

class WatchFs final : public Fs {
 public:
  explicit WatchFs(SimFs& disk) : disk_(disk) {}

  // The write or sync that comes after `skip` others fails once.
  void fail_write_after(uint64_t skip);
  void fail_sync_after(uint64_t skip);
  // The disk is full from that write on, although free_space() said otherwise before.
  void fill_at_write_after(uint64_t skip);
  void set_free(uint64_t bytes);  // the disk has this much space from now on
  void empty_disk();              // ends every kind of full disk
  void disarm();
  bool full() const;

  // The engine's threads may add events at any time, so a caller gets copies.
  size_t event_count() const;
  std::vector<DiskEvent> events_since(size_t first) const;
  bool failed_since(size_t first) const;  // an operation after the first `first` ones had an error

  Result<std::unique_ptr<File>> create(const std::string& path) override;
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override;
  Result<std::unique_ptr<File>> open_read(const std::string& path) override;
  Status rename(const std::string& from, const std::string& to) override;
  Status remove(const std::string& path) override;
  Result<std::vector<std::string>> list(const std::string& folder) override { return disk_.list(folder); }
  Status create_folder(const std::string& folder) override;
  Status sync_folder(const std::string& folder) override;
  Result<uint64_t> free_space(const std::string& folder) override { return disk_.free_space(folder); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    return disk_.lock(folder, note);
  }

 private:
  friend class WatchFile;
  struct Aim {
    bool armed = false;
    uint64_t skip = 0;
    bool hits();  // counts one operation
  };
  template <class Call>
  auto record(DiskEvent event, Call call);
  Result<std::unique_ptr<File>> wrap(Result<std::unique_ptr<File>> file, const std::string& path);
  uint64_t used_bytes() const;

  SimFs& disk_;
  mutable std::recursive_mutex mutex_;  // protects every member below
  std::vector<DiskEvent> events_;
  Aim write_fails_;
  Aim sync_fails_;
  Aim disk_fills_;
  bool full_ = false;
};

// A clock that stands still, unless a test lets each question about the time cost time.
class TestClock final : public Clock {
 public:
  uint64_t wall_ms() override { return tick(); }
  uint64_t steady_ms() override { return tick(); }
  void advance(uint64_t ms) { now_ += ms; }
  void set_cost(uint64_t ms) { cost_ = ms; }

 private:
  uint64_t tick() { return now_ += cost_; }
  std::atomic<uint64_t> now_{1'800'000'000'000};
  std::atomic<uint64_t> cost_{0};
};

}  // namespace vw::model
