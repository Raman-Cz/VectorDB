// Disks and files for the store tests that SimFs does not offer: a fault at one chosen call of any
// kind, a file that claims any size, and a record of each write and sync.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "fs/fs.h"

namespace vw::test {

// Passes every call to another disk. The classes below change single calls.
class ForwardFs : public Fs {
 public:
  explicit ForwardFs(Fs& fs) : fs_(fs) {}
  Result<std::unique_ptr<File>> create(const std::string& path) override { return fs_.create(path); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override { return fs_.create_or_replace(path); }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override { return fs_.open_read(path); }
  Status rename(const std::string& from, const std::string& to) override { return fs_.rename(from, to); }
  Status remove(const std::string& path) override { return fs_.remove(path); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return fs_.list(folder); }
  Status create_folder(const std::string& folder) override { return fs_.create_folder(folder); }
  Status remove_folder(const std::string& folder) override { return fs_.remove_folder(folder); }
  Status sync_folder(const std::string& folder) override { return fs_.sync_folder(folder); }
  Result<uint64_t> free_space(const std::string& folder) override { return fs_.free_space(folder); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    return fs_.lock(folder, note);
  }

 protected:
  Fs& fs_;
};

// One chosen call fails, of any kind. Reads count too, which SimFs does not do. The number counts
// only the calls that the fault is about.
class FaultFs final : public ForwardFs {
 public:
  enum class Fault { kReadError, kShortRead, kFull };
  FaultFs(Fs& fs, Fault fault, uint64_t at) : ForwardFs(fs), fault_(fault), at_(at) {}
  bool reached() const { return calls_ >= at_; }
  bool hit(Fault fault) { return fault == fault_ && ++calls_ == at_; }

  Result<std::unique_ptr<File>> create(const std::string& path) override { return wrap(path, &Fs::create); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override { return wrap(path, &Fs::create_or_replace); }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    VW_ASSIGN(auto file, fs_.open_read(path));
    return std::unique_ptr<File>(std::make_unique<FaultFile>(*this, std::move(file)));
  }
  Status rename(const std::string& from, const std::string& to) override { return hit(Fault::kFull) ? full() : fs_.rename(from, to); }
  Status remove(const std::string& path) override { return hit(Fault::kFull) ? full() : fs_.remove(path); }

 private:
  class FaultFile final : public File {
   public:
    FaultFile(FaultFs& owner, std::unique_ptr<File> file) : owner_(owner), file_(std::move(file)) {}
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
      if (owner_.hit(Fault::kReadError)) return Status(Code::kIoError, "a read error in the middle");
      if (!out.empty() && owner_.hit(Fault::kShortRead)) return file_->read_at(offset, out.first(out.size() - 1));
      return file_->read_at(offset, out);
    }
    Status write_at(uint64_t offset, ByteSpan bytes) override { return owner_.hit(Fault::kFull) ? full() : file_->write_at(offset, bytes); }
    Status sync(SyncKind kind) override { return file_->sync(kind); }
    Result<uint64_t> size() override { return file_->size(); }

   private:
    FaultFs& owner_;
    std::unique_ptr<File> file_;
  };
  static Status full() { return {Code::kResourceExhausted, "the disk is full"}; }
  Result<std::unique_ptr<File>> wrap(const std::string& path, Result<std::unique_ptr<File>> (Fs::*call)(const std::string&)) {
    if (hit(Fault::kFull)) return full();
    VW_ASSIGN(auto file, (fs_.*call)(path));
    return std::unique_ptr<File>(std::make_unique<FaultFile>(*this, std::move(file)));
  }
  Fault fault_;
  uint64_t at_;
  uint64_t calls_ = 0;
};

// Keeps one word for each call that matters for safety, in order. The kind of a sync changes nothing
// on macOS and in SimFs, so only this shows it.
class RecordingFs final : public ForwardFs {
 public:
  using ForwardFs::ForwardFs;
  std::vector<std::string> calls;

  Result<std::unique_ptr<File>> create(const std::string& path) override { return wrap("create", fs_.create(path)); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    return wrap("create", fs_.create_or_replace(path));
  }
  Status rename(const std::string& from, const std::string& to) override {
    calls.emplace_back("rename");
    return fs_.rename(from, to);
  }
  Status sync_folder(const std::string& folder) override {
    calls.emplace_back("sync folder");
    return fs_.sync_folder(folder);
  }

 private:
  class RecordingFile final : public File {
   public:
    RecordingFile(RecordingFs& owner, std::unique_ptr<File> file) : owner_(owner), file_(std::move(file)) {}
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override { return file_->read_at(offset, out); }
    Status write_at(uint64_t offset, ByteSpan bytes) override {
      owner_.calls.emplace_back("write");
      return file_->write_at(offset, bytes);
    }
    Status sync(SyncKind kind) override {
      owner_.calls.emplace_back(kind == SyncKind::kFull ? "sync full" : "sync data");
      return file_->sync(kind);
    }
    Result<uint64_t> size() override { return file_->size(); }

   private:
    RecordingFs& owner_;
    std::unique_ptr<File> file_;
  };
  Result<std::unique_ptr<File>> wrap(const char* call, Result<std::unique_ptr<File>> file) {
    calls.emplace_back(call);
    if (!file.ok()) return file;
    return std::unique_ptr<File>(std::make_unique<RecordingFile>(*this, std::move(file).value()));
  }
};

// A file that claims a size and has zeros everywhere except in its first and last bytes. On a real
// disk this is a sparse file. It needs two blocks.
class SparseFile final : public File {
 public:
  SparseFile(Bytes first, Bytes last, uint64_t size) : first_(std::move(first)), last_(std::move(last)), size_(size) {}
  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
    for (size_t i = 0; i < out.size(); ++i) {
      const uint64_t at = offset + i;
      out[i] = at < first_.size() ? first_[at] : at >= size_ - last_.size() ? last_[at - (size_ - last_.size())] : uint8_t{0};
    }
    return out.size();
  }
  Status write_at(uint64_t, ByteSpan) override { return {Code::kIoError, "read only"}; }
  Status sync(SyncKind) override { return {}; }
  Result<uint64_t> size() override { return size_; }

 private:
  Bytes first_;
  Bytes last_;
  uint64_t size_;
};

}  // namespace vw::test
