// A view of a disk that can only be read. The check and salvage look at files through it.
// Promise: no call changes the real disk, whatever the code above it does.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fs/fs.h"

namespace vw {

inline Status view_is_read_only() { return {Code::kInternal, "a view that can only be read was asked to change the disk"}; }

class ReadOnlyFile : public File {
 public:
  explicit ReadOnlyFile(std::unique_ptr<File> file) : file_(std::move(file)) {}
  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override { return file_->read_at(offset, out); }
  Result<uint64_t> size() override { return file_->size(); }
  Status write_at(uint64_t, ByteSpan) final { return view_is_read_only(); }
  Status sync(SyncKind) final { return view_is_read_only(); }

 protected:
  const std::unique_ptr<File> file_;
};

class ReadOnlyFs : public Fs {
 public:
  explicit ReadOnlyFs(Fs& disk) : disk_(disk) {}
  Result<std::unique_ptr<File>> open_read(const std::string& path) override { return disk_.open_read(path); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return disk_.list(folder); }
  Result<uint64_t> free_space(const std::string& folder) final { return disk_.free_space(folder); }
  Result<std::string> full_path(const std::string& folder) final { return disk_.full_path(folder); }

  Result<std::unique_ptr<File>> create(const std::string&) final { return view_is_read_only(); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string&) final { return view_is_read_only(); }
  Status rename(const std::string&, const std::string&) final { return view_is_read_only(); }
  Status remove(const std::string&) final { return view_is_read_only(); }
  Status create_folder(const std::string&) final { return view_is_read_only(); }
  Status remove_folder(const std::string&) final { return view_is_read_only(); }
  Status sync_folder(const std::string&) final { return view_is_read_only(); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string&, const std::string&) final { return view_is_read_only(); }

 protected:
  Fs& disk_;
};

}  // namespace vw
