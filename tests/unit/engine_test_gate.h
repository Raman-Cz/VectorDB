// A file system between the engine and the simulated disk. A test looks at each call first: it can
// refuse the call, wait in it, or stop with an exception.
#pragma once

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "engine_test_machine.h"

namespace vw::test {

class GateFs : public Fs {
 public:
  // `what` is the name of the function, for example "create" or "sync". A bad status is the answer,
  // and the disk does not see the call.
  using Gate = std::function<Status(const std::string& what, const std::string& path)>;

  explicit GateFs(SimFs& disk) : disk_(disk) {}
  void set(Gate gate) {
    std::lock_guard guard(mutex_);
    gate_ = std::move(gate);
  }
  void open_all() { set(nullptr); }

  Result<std::unique_ptr<File>> create(const std::string& path) override {
    VW_TRY(ask("create", path));
    return wrap(disk_.create(path), path);
  }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    VW_TRY(ask("create", path));
    return wrap(disk_.create_or_replace(path), path);
  }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    VW_TRY(ask("open_read", path));
    return wrap(disk_.open_read(path), path);
  }
  Status rename(const std::string& from, const std::string& to) override {
    VW_TRY(ask("rename", from));
    return disk_.rename(from, to);
  }
  Status remove(const std::string& path) override {
    VW_TRY(ask("remove", path));
    return disk_.remove(path);
  }
  Result<std::vector<std::string>> list(const std::string& folder) override {
    VW_TRY(ask("list", folder));
    return disk_.list(folder);
  }
  Status create_folder(const std::string& folder) override {
    VW_TRY(ask("create_folder", folder));
    return disk_.create_folder(folder);
  }
  Status remove_folder(const std::string& folder) override {
    VW_TRY(ask("remove_folder", folder));
    return disk_.remove_folder(folder);
  }
  Status sync_folder(const std::string& folder) override {
    VW_TRY(ask("sync_folder", folder));
    return disk_.sync_folder(folder);
  }
  Result<uint64_t> free_space(const std::string& folder) override {
    VW_TRY(ask("free_space", folder));
    return disk_.free_space(folder);
  }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    VW_TRY(ask("lock", folder));
    return disk_.lock(folder, note);
  }

 private:
  class GateFile : public File {
   public:
    GateFile(GateFs& fs, std::unique_ptr<File> file, std::string path) : fs_(fs), file_(std::move(file)), path_(std::move(path)) {}
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
      VW_TRY(fs_.ask("read", path_));
      return file_->read_at(offset, out);
    }
    Status write_at(uint64_t offset, ByteSpan bytes) override {
      VW_TRY(fs_.ask("write", path_));
      return file_->write_at(offset, bytes);
    }
    Status sync(SyncKind kind) override {
      VW_TRY(fs_.ask("sync", path_));
      return file_->sync(kind);
    }
    Result<uint64_t> size() override { return file_->size(); }

   private:
    GateFs& fs_;
    std::unique_ptr<File> file_;
    std::string path_;
  };

  Status ask(const std::string& what, const std::string& path) {
    Gate gate;
    {
      std::lock_guard guard(mutex_);
      gate = gate_;
    }
    return gate ? gate(what, path) : Status();  // without the lock, because a gate can wait
  }
  Result<std::unique_ptr<File>> wrap(Result<std::unique_ptr<File>> file, const std::string& path) {
    if (!file.ok()) return file;
    return std::unique_ptr<File>(std::make_unique<GateFile>(*this, std::move(file).value(), path));
  }

  SimFs& disk_;
  std::mutex mutex_;  // protects gate_
  Gate gate_;
};

// An open database with the collection "docs" behind a gate. In manual mode its clock is simulated.
struct GateMachine {
  explicit GateMachine(const Options& the_options = manual_options(), const CollectionSpec& spec = docs_spec())
      : env{fs, the_options.manual ? static_cast<Clock&>(clock) : real_env().clock, random}, options(the_options) {
    REQUIRE_OK(open());
    must(db->create_collection(spec));
  }
  ~GateMachine() {
    fs.open_all();
    db.reset();
  }
  GateMachine(const GateMachine&) = delete;
  GateMachine& operator=(const GateMachine&) = delete;
  Status open() {
    db.reset();
    auto opened = Database::open(env, "db", options);
    if (opened.ok()) db = opened.value();
    return opened.status();
  }
  int count(const std::string& ending) {
    const auto names = must(disk.list("db"));
    return static_cast<int>(std::ranges::count_if(names, [&](const std::string& name) { return name.ends_with(ending); }));
  }

  SimFs disk{1};
  GateFs fs{disk};
  SimClock clock;
  SimRandom random{1};
  Env env;
  Options options;
  std::shared_ptr<Database> db;
};

}  // namespace vw::test
