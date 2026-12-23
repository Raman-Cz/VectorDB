// Files that exist only as bytes in memory. A target opens its input this way, without a disk.
// Promise: nothing here can change. Every call that would write is an error.
#pragma once

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "fs/fs.h"

namespace vw::fuzz {

inline Status only_reads() { return {Code::kIoError, "this folder can only be read"}; }

class BytesFile final : public File {
 public:
  explicit BytesFile(std::shared_ptr<const Bytes> bytes) : bytes_(std::move(bytes)) {}
  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
    if (offset >= bytes_->size()) return size_t{0};
    const size_t count = std::min<size_t>(out.size(), bytes_->size() - offset);
    std::ranges::copy(ByteSpan(*bytes_).subspan(offset, count), out.begin());
    return count;
  }
  Status write_at(uint64_t, ByteSpan) override { return only_reads(); }
  Status sync(SyncKind) override { return only_reads(); }
  Result<uint64_t> size() override { return uint64_t{bytes_->size()}; }

 private:
  std::shared_ptr<const Bytes> bytes_;
};

// One folder. Every path is in it, whatever its folder is called.
class BytesFolder final : public Fs {
 public:
  void add(const std::string& name, Bytes bytes) { files_[name] = std::make_shared<const Bytes>(std::move(bytes)); }

  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    const auto file = files_.find(path.substr(path.rfind('/') + 1));
    if (file == files_.end()) return Status(Code::kNotFound, path + " does not exist");
    return std::unique_ptr<File>(std::make_unique<BytesFile>(file->second));
  }
  Result<std::vector<std::string>> list(const std::string&) override {
    std::vector<std::string> names;
    for (const auto& [name, bytes] : files_) names.push_back(name);
    return names;
  }
  Result<std::unique_ptr<File>> create(const std::string&) override { return only_reads(); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string&) override { return only_reads(); }
  Status rename(const std::string&, const std::string&) override { return only_reads(); }
  Status remove(const std::string&) override { return only_reads(); }
  Status create_folder(const std::string&) override { return only_reads(); }
  Status remove_folder(const std::string&) override { return only_reads(); }
  Status sync_folder(const std::string&) override { return only_reads(); }
  Result<uint64_t> free_space(const std::string&) override { return only_reads(); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string&, const std::string&) override { return only_reads(); }

 private:
  std::map<std::string, std::shared_ptr<const Bytes>> files_;
};

}  // namespace vw::fuzz
