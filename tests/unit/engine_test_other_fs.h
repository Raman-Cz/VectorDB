// A disk that passes every call on. A test overrides the one call that it wants to change.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "fs/fs.h"

namespace vw::test {

class OtherFs : public Fs {
 public:
  explicit OtherFs(Fs& disk) : disk_(disk) {}
  Result<std::unique_ptr<File>> create(const std::string& path) override { return disk_.create(path); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override { return disk_.create_or_replace(path); }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override { return disk_.open_read(path); }
  Status rename(const std::string& from, const std::string& to) override { return disk_.rename(from, to); }
  Status remove(const std::string& path) override { return disk_.remove(path); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return disk_.list(folder); }
  Status create_folder(const std::string& folder) override { return disk_.create_folder(folder); }
  Status remove_folder(const std::string& folder) override { return disk_.remove_folder(folder); }
  Status sync_folder(const std::string& folder) override { return disk_.sync_folder(folder); }
  Result<uint64_t> free_space(const std::string& folder) override { return disk_.free_space(folder); }
  Result<std::string> full_path(const std::string& folder) override { return disk_.full_path(folder); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override { return disk_.lock(folder, note); }

 protected:
  Fs& disk_;
};

// Calls `before` at the start of each lock. If it gives an error, the lock fails with it.
class LockWatchFs final : public OtherFs {
 public:
  LockWatchFs(Fs& disk, std::function<Status()> before) : OtherFs(disk), before_(std::move(before)) {}
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    VW_TRY(before_());
    return OtherFs::lock(folder, note);
  }

 private:
  const std::function<Status()> before_;
};

}  // namespace vw::test
