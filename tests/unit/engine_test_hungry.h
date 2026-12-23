// A disk whose calls need memory, as those of the real disk do: once before anything happens, and
// once after it. The simulated disk itself always gets its memory, because a real disk needs none.
#pragma once

#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "failing_new.h"
#include "fs/sim_fs.h"

namespace vw::test {

template <typename Work>
auto with_memory(const Work& work) -> decltype(work()) {
  const Counting off(false);
  return work();
}

inline void need_memory() { ::operator delete(::operator new(1)); }

template <typename Work>
auto hungry(const Work& work) -> decltype(work()) {
  need_memory();
  auto result = with_memory(work);
  need_memory();
  return result;
}

class HungryFs : public Fs {
 public:
  explicit HungryFs(SimFs& disk) : disk_(disk) {}

  Result<std::unique_ptr<File>> create(const std::string& path) override {
    return hungry([&] { return wrap(disk_.create(path)); });
  }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    return hungry([&] { return wrap(disk_.create_or_replace(path)); });
  }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    return hungry([&] { return wrap(disk_.open_read(path)); });
  }
  Status rename(const std::string& from, const std::string& to) override { return hungry([&] { return disk_.rename(from, to); }); }
  Status remove(const std::string& path) override { return hungry([&] { return disk_.remove(path); }); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return hungry([&] { return disk_.list(folder); }); }
  Status create_folder(const std::string& folder) override { return hungry([&] { return disk_.create_folder(folder); }); }
  Status remove_folder(const std::string& folder) override { return hungry([&] { return disk_.remove_folder(folder); }); }
  Status sync_folder(const std::string& folder) override { return hungry([&] { return disk_.sync_folder(folder); }); }
  Result<uint64_t> free_space(const std::string& folder) override { return hungry([&] { return disk_.free_space(folder); }); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    return hungry([&] { return disk_.lock(folder, note); });
  }

 private:
  class HungryFile : public File {
   public:
    explicit HungryFile(std::unique_ptr<File> file) : file_(std::move(file)) {}
    ~HungryFile() override {
      const Counting off(false);
      file_.reset();
    }
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
      return hungry([&] { return file_->read_at(offset, out); });
    }
    Status write_at(uint64_t offset, ByteSpan bytes) override { return hungry([&] { return file_->write_at(offset, bytes); }); }
    Status sync(SyncKind kind) override { return hungry([&] { return file_->sync(kind); }); }
    Result<uint64_t> size() override { return hungry([&] { return file_->size(); }); }

   private:
    std::unique_ptr<File> file_;
  };
  static Result<std::unique_ptr<File>> wrap(Result<std::unique_ptr<File>> file) {
    if (!file.ok()) return file.status();
    return std::unique_ptr<File>(std::make_unique<HungryFile>(std::move(file).value()));
  }

  SimFs& disk_;
};

}  // namespace vw::test
