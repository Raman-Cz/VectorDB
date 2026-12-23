// The disk as the engine sees it: a file that cannot be created is no reason to stop.
// Promise: a create that fails has written nothing. After its name is surely gone, the error is
// kResourceExhausted, like for a full disk, and the callers go on and try again later. A typical
// cause is "too many open files". All other calls go to the real disk unchanged.
// Design: docs/DESIGN.md section 4.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "base/plant.h"
#include "fs/fs.h"

namespace vw {

class NewFileFs : public Fs {
 public:
  explicit NewFileFs(Fs& disk) : disk_(disk) {}
  Result<std::unique_ptr<File>> create(const std::string& path) override { return or_nothing(disk_.create(path), path); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    return or_nothing(disk_.create_or_replace(path), path);
  }

  Result<std::unique_ptr<File>> open_read(const std::string& path) override { return disk_.open_read(path); }
  Status rename(const std::string& from, const std::string& to) override { return disk_.rename(from, to); }
  Status remove(const std::string& path) override { return disk_.remove(path); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return disk_.list(folder); }
  Status create_folder(const std::string& folder) override { return disk_.create_folder(folder); }
  Status remove_folder(const std::string& folder) override { return disk_.remove_folder(folder); }
  Status sync_folder(const std::string& folder) override { return disk_.sync_folder(folder); }
  Result<uint64_t> free_space(const std::string& folder) override { return disk_.free_space(folder); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    return disk_.lock(folder, note);
  }

 private:
  Result<std::unique_ptr<File>> or_nothing(Result<std::unique_ptr<File>> file, const std::string& path) {
    if (file.status().code() != Code::kIoError || VW_PLANT("engine.failed_create_ends_writing")) return file;
    // An empty log that stays could hide later groups. So the error keeps its code if the name may exist.
    const Status removed = disk_.remove(path);
    const bool gone = removed.ok() || removed.code() == Code::kNotFound || VW_PLANT("engine.failed_create_leaves_a_name");
    return gone ? Status(Code::kResourceExhausted, file.status().message()) : file.status();
  }

  Fs& disk_;
};

}  // namespace vw
