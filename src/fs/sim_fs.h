// A simulated disk that can lose power, fail, fill up and rot.
// Promise: it is never kinder than a real disk. Content that was not synced may be old, new,
// torn or garbage after a power cut. A name whose folder was not synced may be missing.
// One seed gives one run.
// Design: docs/DESIGN.md section 16, docs/research/07-storage-and-testing.md answer Q4.
//
// Every call that changes the disk is one operation with a number, starting at 1. A test runs a
// workload once to count the operations, and then again with a crash at each number.
#pragma once

#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>

#include "fs/fs.h"

namespace vw {

class SimFs final : public Fs {
 public:
  explicit SimFs(uint64_t seed);
  ~SimFs() override;

  // --- Faults. All of them stay set until they are changed. ---
  // The disk stops at operation `number`. That operation may have happened, in part or fully.
  // Every later call fails until power_cut() or process_kill().
  void crash_at(uint64_t number);
  // The sync with this operation number fails. Part of its data reaches the disk. A later sync
  // reports success although the data is gone, as real systems do.
  void fail_sync_at(uint64_t number);
  void fail_write_at(uint64_t number);
  void set_capacity(uint64_t bytes);
  // Reads that touch this file fail.
  void set_unreadable(const std::string& path, bool unreadable);

  // --- What happens to the machine. Open files stay valid objects, but every call on them fails. ---
  void power_cut();     // keeps only what was safe, plus a random part of the rest
  void process_kill();  // keeps everything that was written

  // --- Looking at the disk without changing it. ---
  uint64_t operations() const;
  bool stopped() const;
  std::optional<Bytes> content(const std::string& path) const;
  std::vector<std::string> trace() const;  // one line for each operation
  // Damages stored bytes, both in the cache and on the disk.
  bool flip_bit(const std::string& path, uint64_t bit);
  void overwrite(const std::string& path, uint64_t offset, ByteSpan bytes);

  // --- Fs ---
  Result<std::unique_ptr<File>> create(const std::string& path) override;
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override;
  Result<std::unique_ptr<File>> open_read(const std::string& path) override;
  Status rename(const std::string& from, const std::string& to) override;
  Status remove(const std::string& path) override;
  Result<std::vector<std::string>> list(const std::string& folder) override;
  Status create_folder(const std::string& folder) override;
  Status sync_folder(const std::string& folder) override;
  Result<uint64_t> free_space(const std::string& folder) override;
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override;

 private:
  friend class SimFile;
  friend class SimLock;

  struct Write {
    uint64_t offset;
    Bytes bytes;
  };
  struct Node {
    Bytes cache;                 // what a read sees
    Bytes durable;               // what survives a power cut
    std::vector<Write> pending;  // written since the last good sync, in order
  };
  using NodePtr = std::shared_ptr<Node>;
  struct NameChange {
    std::string name;     // full path
    NodePtr node;         // the file that has this name after the change; null means removed
    std::string from;     // for a rename: the name that disappears in the same step
  };
  enum class Step { kGo, kCrash, kFail };

  Step begin(const std::string& what);  // counts one operation; the caller holds mutex_
  Status stopped_error() const;
  uint64_t used_bytes() const;
  uint64_t pick(uint64_t bound);  // 0 .. bound - 1
  bool coin() { return pick(2) == 0; }
  void persist_random_part(Node& node);
  Bytes survive(const Node& node);
  static void apply(Bytes& target, const Write& write, uint64_t limit);
  Result<std::unique_ptr<File>> create_node(const std::string& path, bool replace);

  Status file_write(uint64_t life, const NodePtr& node, const std::string& path, uint64_t offset, ByteSpan bytes);
  Status file_sync(uint64_t life, const NodePtr& node, const std::string& path);
  Result<size_t> file_read(uint64_t life, const NodePtr& node, const std::string& path, uint64_t offset,
                           std::span<uint8_t> out);
  Result<uint64_t> file_size(uint64_t life, const NodePtr& node);

  mutable std::mutex mutex_;  // protects every member below
  std::mt19937_64 random_;
  uint64_t life_ = 1;  // goes up at each power cut or kill; older file objects then fail
  uint64_t operations_ = 0;
  uint64_t crash_at_ = 0;
  uint64_t fail_sync_at_ = 0;
  uint64_t fail_write_at_ = 0;
  uint64_t capacity_ = UINT64_MAX;
  bool stopped_ = false;
  std::map<std::string, NodePtr> names_now_;
  std::map<std::string, NodePtr> names_durable_;
  std::vector<NameChange> name_changes_;  // since the last sync of their folder, in order
  std::set<std::string> folders_now_;
  std::set<std::string> folders_durable_;
  std::set<std::string> unreadable_;
  std::set<std::string> locks_;
  std::vector<std::string> trace_;
};

class SimClock final : public Clock {
 public:
  uint64_t wall_ms() override { return now_.load(); }
  uint64_t steady_ms() override { return now_.load(); }
  void advance(uint64_t ms) { now_ += ms; }

 private:
  std::atomic<uint64_t> now_{1'800'000'000'000};
};

class SimRandom final : public Random {
 public:
  explicit SimRandom(uint64_t seed) : random_(seed) {}
  void fill(std::span<uint8_t> out) override;

 private:
  std::mutex mutex_;  // protects random_
  std::mt19937_64 random_;
};

}  // namespace vw
