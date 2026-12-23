// A disk that counts the open files and the reads, and that refuses too many open files, as an
// operating system does (often at 256). It can also call a function at each read and write.
#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "store_test_disks.h"

namespace vw::test {

class CountingFs final : public ForwardFs {
 public:
  explicit CountingFs(Fs& fs, int limit = 1 << 30) : ForwardFs(fs), limit_(limit) {}
  int open_files() const { return open_; }
  int most_open_files() const { return most_; }
  int reads() const { return reads_; }
  // Only while no other thread uses the disk. An empty function ends it.
  void watch(std::function<void()> look) { look_ = std::move(look); }

  Result<std::unique_ptr<File>> create(const std::string& path) override { return wrap(path, &Fs::create); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override { return wrap(path, &Fs::create_or_replace); }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override { return wrap(path, &Fs::open_read); }

 private:
  class CountedFile final : public File {
   public:
    CountedFile(CountingFs& owner, std::unique_ptr<File> file) : owner_(owner), file_(std::move(file)) {}
    ~CountedFile() override { --owner_.open_; }
    CountedFile(const CountedFile&) = delete;
    CountedFile& operator=(const CountedFile&) = delete;
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
      ++owner_.reads_;
      if (owner_.look_) owner_.look_();
      return file_->read_at(offset, out);
    }
    Status write_at(uint64_t offset, ByteSpan bytes) override {
      if (owner_.look_) owner_.look_();
      return file_->write_at(offset, bytes);
    }
    Status sync(SyncKind kind) override { return file_->sync(kind); }
    Result<uint64_t> size() override { return file_->size(); }

   private:
    CountingFs& owner_;
    std::unique_ptr<File> file_;
  };
  // An object of this class exists only together with one open file, so the count is always right.
  Result<std::unique_ptr<File>> wrap(const std::string& path, Result<std::unique_ptr<File>> (Fs::*call)(const std::string&)) {
    if (open_ >= limit_) return Status(Code::kIoError, "open " + path + ": Too many open files");
    VW_ASSIGN(auto file, (fs_.*call)(path));
    const int now = ++open_;
    for (int most = most_; now > most && !most_.compare_exchange_weak(most, now);) {}
    return std::unique_ptr<File>(std::make_unique<CountedFile>(*this, std::move(file)));
  }

  const int limit_;
  std::function<void()> look_;
  std::atomic<int> open_{0};
  std::atomic<int> most_{0};
  std::atomic<int> reads_{0};
};

}  // namespace vw::test
