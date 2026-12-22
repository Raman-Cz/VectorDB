#include "model/watch_fs.h"

#include <algorithm>
#include <cstdint>

namespace vw::model {
namespace {

Code code_of(const Status& status) { return status.code(); }
template <class T>
Code code_of(const Result<T>& result) {
  return result.status().code();
}

const char* verb_name(Verb verb) {
  switch (verb) {
    case Verb::kCreate: return "create";
    case Verb::kWrite: return "write";
    case Verb::kSync: return "sync";
    case Verb::kRename: return "rename to";
    case Verb::kRemove: return "remove";
    case Verb::kCreateFolder: return "create folder";
    case Verb::kSyncFolder: return "sync folder";
  }
  return "?";
}

}  // namespace

std::string describe(const DiskEvent& event) {
  std::string line = std::to_string(event.number) + " " + verb_name(event.verb) + " " + event.path;
  if (event.verb == Verb::kWrite) {
    line += " at " + std::to_string(event.offset) + ", " + std::to_string(event.size) + " bytes";
  }
  if (event.result != Code::kOk) line += std::string("  -> ") + code_name(event.result);
  return line;
}

bool WatchFs::Aim::hits() {
  if (!armed) return false;
  if (skip-- > 0) return false;
  armed = false;
  return true;
}

template <class Call>
auto WatchFs::record(DiskEvent event, Call call) {
  std::lock_guard guard(mutex_);
  const uint64_t before = disk_.operations();
  if (event.verb == Verb::kWrite && disk_fills_.hits()) set_free(0);
  if (event.verb == Verb::kWrite && write_fails_.hits()) disk_.fail_write_at(before + 1);
  if ((event.verb == Verb::kSync || event.verb == Verb::kSyncFolder) && sync_fails_.hits()) {
    disk_.fail_sync_at(before + 1);
  }
  auto result = call();
  if (disk_.operations() > before) {
    event.number = disk_.operations();
    event.result = code_of(result);
    events_.push_back(std::move(event));
  }
  return result;
}

class WatchFile final : public File {
 public:
  WatchFile(WatchFs& fs, std::unique_ptr<File> file, std::string path)
      : fs_(fs), file_(std::move(file)), path_(std::move(path)) {}
  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override { return file_->read_at(offset, out); }
  Status write_at(uint64_t offset, ByteSpan bytes) override {
    return fs_.record({0, Verb::kWrite, path_, offset, bytes.size(), Code::kOk},
                      [&] { return file_->write_at(offset, bytes); });
  }
  Status sync(SyncKind kind) override {
    return fs_.record({0, Verb::kSync, path_, 0, 0, Code::kOk}, [&] { return file_->sync(kind); });
  }
  Result<uint64_t> size() override { return file_->size(); }

 private:
  WatchFs& fs_;
  std::unique_ptr<File> file_;
  std::string path_;
};

bool WatchFs::full() const {
  std::lock_guard guard(mutex_);
  return full_;
}
size_t WatchFs::event_count() const {
  std::lock_guard guard(mutex_);
  return events_.size();
}
std::vector<DiskEvent> WatchFs::events_since(size_t first) const {
  std::lock_guard guard(mutex_);
  return {events_.begin() + static_cast<std::ptrdiff_t>(std::min(first, events_.size())), events_.end()};
}
bool WatchFs::failed_since(size_t first) const {
  std::lock_guard guard(mutex_);
  return std::any_of(events_.begin() + static_cast<std::ptrdiff_t>(std::min(first, events_.size())), events_.end(),
                     [](const DiskEvent& event) { return event.result != Code::kOk; });
}

void WatchFs::fail_write_after(uint64_t skip) {
  std::lock_guard guard(mutex_);
  write_fails_ = {true, skip};
}
void WatchFs::fail_sync_after(uint64_t skip) {
  std::lock_guard guard(mutex_);
  sync_fails_ = {true, skip};
}
void WatchFs::fill_at_write_after(uint64_t skip) {
  std::lock_guard guard(mutex_);
  disk_fills_ = {true, skip};
}
void WatchFs::disarm() {
  std::lock_guard guard(mutex_);
  write_fails_ = sync_fails_ = disk_fills_ = {};
}

uint64_t WatchFs::used_bytes() const {
  // The capacity is unlimited here, so the free space tells how much is used.
  disk_.set_capacity(UINT64_MAX);
  const Result<uint64_t> free = disk_.free_space(".");
  return free.ok() ? UINT64_MAX - free.value() : 0;
}
void WatchFs::set_free(uint64_t bytes) {
  std::lock_guard guard(mutex_);
  if (disk_.stopped()) return;
  disk_.set_capacity(used_bytes() + bytes);
  full_ = true;
}
void WatchFs::empty_disk() {
  std::lock_guard guard(mutex_);
  disk_.set_capacity(UINT64_MAX);
  full_ = false;
}

Result<std::unique_ptr<File>> WatchFs::wrap(Result<std::unique_ptr<File>> file, const std::string& path) {
  if (!file.ok()) return file.status();
  return std::unique_ptr<File>(std::make_unique<WatchFile>(*this, std::move(file).value(), path));
}
Result<std::unique_ptr<File>> WatchFs::create(const std::string& path) {
  return wrap(record({0, Verb::kCreate, path, 0, 0, Code::kOk}, [&] { return disk_.create(path); }), path);
}
Result<std::unique_ptr<File>> WatchFs::create_or_replace(const std::string& path) {
  return wrap(record({0, Verb::kCreate, path, 0, 0, Code::kOk}, [&] { return disk_.create_or_replace(path); }), path);
}
Result<std::unique_ptr<File>> WatchFs::open_read(const std::string& path) { return wrap(disk_.open_read(path), path); }
Status WatchFs::rename(const std::string& from, const std::string& to) {
  return record({0, Verb::kRename, to, 0, 0, Code::kOk}, [&] { return disk_.rename(from, to); });
}
Status WatchFs::remove(const std::string& path) {
  return record({0, Verb::kRemove, path, 0, 0, Code::kOk}, [&] { return disk_.remove(path); });
}
Status WatchFs::create_folder(const std::string& folder) {
  return record({0, Verb::kCreateFolder, folder, 0, 0, Code::kOk}, [&] { return disk_.create_folder(folder); });
}
Status WatchFs::sync_folder(const std::string& folder) {
  return record({0, Verb::kSyncFolder, folder, 0, 0, Code::kOk}, [&] { return disk_.sync_folder(folder); });
}

}  // namespace vw::model
