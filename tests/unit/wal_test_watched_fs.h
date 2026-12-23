// A disk between the log and the real or simulated one. It counts what is read, and it fails, lies
// or forgets where a test asks for it.
#pragma once

#include <algorithm>

#include "wal_test_log.h"

namespace vw::test {

class WatchedFs final : public Fs {
 public:
  explicit WatchedFs(Fs& below) : below_(below) {}
  uint64_t bytes_read = 0;
  uint64_t largest_read = 0;
  std::string path;  // the file that the settings below are about
  uint64_t fails_from = UINT64_MAX;  // a read that touches this position or a later one fails
  bool short_reads = false;          // give fewer bytes instead of an error
  bool no_size = false;              // size() fails
  bool gone = false;                 // the name is in the list, but the file cannot be opened
  std::optional<uint64_t> pretended_size;
  bool forgets_writes = false;  // for all files: a write reports success and stores nothing

  Result<std::unique_ptr<File>> open_read(const std::string& name) override {
    if (gone && name == path) return Status(Code::kNotFound, name + " does not exist");
    return watch(below_.open_read(name), name);
  }
  Result<std::unique_ptr<File>> create(const std::string& name) override { return watch(below_.create(name), name); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return below_.list(folder); }
  Status sync_folder(const std::string& folder) override { return below_.sync_folder(folder); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string&) override { return unexpected(); }
  Status rename(const std::string&, const std::string&) override { return unexpected(); }
  Status remove(const std::string&) override { return unexpected(); }
  Status create_folder(const std::string&) override { return unexpected(); }
  Status remove_folder(const std::string&) override { return unexpected(); }
  Result<uint64_t> free_space(const std::string&) override { return unexpected(); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string&, const std::string&) override { return unexpected(); }

 private:
  class WatchedFile final : public File {
   public:
    WatchedFile(WatchedFs& fs, std::unique_ptr<File> below, bool chosen) : fs_(fs), below_(std::move(below)), chosen_(chosen) {}
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
      if (chosen_ && offset + out.size() > fs_.fails_from) {
        if (!fs_.short_reads) return Status(Code::kIoError, "bad sector");
        return below_->read_at(offset, out.first(fs_.fails_from > offset ? fs_.fails_from - offset : 0));
      }
      fs_.bytes_read += out.size();
      fs_.largest_read = std::max<uint64_t>(fs_.largest_read, out.size());
      return below_->read_at(offset, out);
    }
    Status write_at(uint64_t offset, ByteSpan bytes) override { return fs_.forgets_writes ? Status() : below_->write_at(offset, bytes); }
    Status sync(SyncKind kind) override { return below_->sync(kind); }
    Result<uint64_t> size() override {
      if (chosen_ && fs_.no_size) return Status(Code::kIoError, "bad inode");
      if (chosen_ && fs_.pretended_size.has_value()) return *fs_.pretended_size;
      return below_->size();
    }

   private:
    WatchedFs& fs_;
    std::unique_ptr<File> below_;
    bool chosen_;
  };

  Result<std::unique_ptr<File>> watch(Result<std::unique_ptr<File>> file, const std::string& name) {
    if (!file.ok()) return file.status();
    return std::unique_ptr<File>(std::make_unique<WatchedFile>(*this, std::move(file).value(), name == path));
  }
  static Status unexpected() { return {Code::kInternal, "the log must not call this"}; }

  Fs& below_;
};

}  // namespace vw::test
