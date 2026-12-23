// A simulated disk that can lose power, fail, fill up and rot.
// Promise: it is never kinder than a real disk, except for the list below.
// One seed gives one run: the same calls then give the same trace and the same content.
// Design: docs/DESIGN.md section 16, docs/research/07-storage-and-testing.md answer Q4.
//
// What it does for some seeds, and what a real disk does too:
// - Power cut, content: each block with unsynced writes is old, new, torn or garbage. Blocks have
//   512 bytes for half of the seeds and 4096 for the others. Safe bytes in such a block suffer too,
//   other blocks never do. Garbage is random, or the bytes that a removed file had at this place.
// - Power cut, names: each change since the last sync of its folder arrives or not, in any order. A
//   rename is two changes, so both names can exist (then they are one file), or `from` is gone and
//   `to` is still old. A lost folder takes everything below it along.
// - Failed sync: a part of the data reaches the disk, the rest is lost, and the next sync says ok.
//   Reads show the new content, or the old content at once, or the old content some reads later or
//   after a kill. While a file is open, "later" does not change its length.
// - Full disk (less than one block is free): new blocks are always refused, also in a hole. Half of
//   all other changes are refused: create, rename, remove, lock and a write over old bytes.
//   A removed file gives its space back after a sync of its folder, for half of the files only up to
//   20 calls after it.
//
// Where a real disk can be worse:
// - After a power cut, a block can give a read error (docs/DESIGN.md section 15). Here only
//   set_unreadable does this. Blocks without an unsynced write are always safe here (section 5).
// - A sync can fail because the disk is full. Here only the numbers of fail_sync_at make it fail.
// - A rename or a remove can report an error although it happened. Here it then never happened.
// - A removed file keeps its space as long as somebody has it open. Here a folder sync is enough.
// - Closing any second handle of LOCK drops the lock of the process. Here the lock stays.
// Renaming a folder is refused here; a real disk allows it.
//
// Every call that changes the disk is one operation with a number, starting at 1. A test runs a
// workload once to count the operations, and then again with a crash at each number.
// Calls that change nothing (a missing file, an existing folder, a lock that is taken) do not count.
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

  // --- Faults ---
  // Numbers add up: a second call does not forget the first number. The number 0 forgets all
  // numbers of that list, and power_cut() and process_kill() forget the numbers of every list.
  //
  // The disk stops at operation `number`. That operation may have happened, in part or fully.
  // Every later call fails until power_cut() or process_kill().
  void crash_at(uint64_t number);
  // The disk stops now, between two operations. A test that cuts the power calls this first and then
  // ends its old program. Without that, threads of the old program could still remove files of the new one.
  void stop();
  // Both add to one list: the operation with this number fails, of any kind. A failed write or sync
  // may have happened in part. A later sync reports success although the data is gone, as real
  // systems do. A failed name change did not happen, but create_or_replace may have lost the old file.
  void fail_sync_at(uint64_t number);
  void fail_write_at(uint64_t number);
  // The call with this number among those that only look fails: open_read, read_at, size, list and
  // free_space. reads() counts them.
  void fail_read_at(uint64_t number);
  // These two stay set until they are changed.
  void set_capacity(uint64_t bytes);
  void set_unreadable(const std::string& path, bool unreadable);  // read_at of this file fails

  // --- What happens to the machine. Open files stay valid objects, but every call on them fails.
  // Names do not know who uses them, so no thread of the old program may run any more: see stop(). ---
  void power_cut();     // keeps only what was safe, plus a random part of the rest
  void process_kill();  // keeps everything that was written

  // --- Looking at the disk without changing it. These calls are not counted and never fail. ---
  uint64_t operations() const;
  uint64_t reads() const;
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
  Status remove_folder(const std::string& folder) override;
  Status sync_folder(const std::string& folder) override;
  Result<uint64_t> free_space(const std::string& folder) override;
  // One operation. LOCK is a normal file: it takes a block, `list` shows it, and removing it breaks
  // the lock, as on a real disk.
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override;

 private:
  friend class SimFile;
  friend class SimLock;

  struct Write {
    uint64_t offset;
    Bytes bytes;
  };
  struct Node {
    bool folder = false;
    Bytes cache;                 // what a read sees
    Bytes durable;               // what survives a power cut
    std::vector<Write> pending;  // written since the last good sync, in order
    std::vector<bool> blocks;    // the 4096-byte blocks that take space; the others are holes
    uint64_t old_after = 0;      // the read that shows the old content after a failed sync; 0 is never
  };
  using NodePtr = std::shared_ptr<Node>;
  using Names = std::map<std::string, NodePtr>;  // the key is the full path
  struct NameChange {
    std::string name;
    NodePtr node;  // null means that the name is gone
  };
  struct FreedSpace {
    std::string folder;
    uint64_t blocks;
    uint64_t until;  // the space is free from this call on, see calls()
  };
  struct Handle {
    uint64_t life;
    NodePtr node;
    std::string path;
    bool writable;
  };
  enum class Step { kGo, kCrash, kFail, kFull };

  uint64_t pick(uint64_t bound);  // 0 .. bound - 1
  bool coin() { return pick(2) == 0; }

  // The caller of every function below holds mutex_.
  Step begin(const std::string& what);              // counts one operation
  Step begin_name_change(const std::string& what);  // the same, but a full disk can refuse it
  Status begin_read(const std::string& what);       // counts one call that only looks
  Status stopped_error() const;
  Status error_of(Step step, const std::string& what) const;
  bool dead(const Handle& handle) const;
  void end_life(const std::string& what);

  static bool is_folder(const Names& names, const std::string& path);
  Status need_folder(const std::string& path) const;  // the error of a real disk if it is not a folder
  static void apply(Names& names, const NameChange& change);
  void set_name(const std::string& path, const NodePtr& node);
  Result<std::unique_ptr<File>> create_node(const std::string& path, bool replace);

  uint64_t calls() const { return operations_ + reads_; }
  uint64_t free_bytes() const;
  bool is_full() const;
  uint64_t room_for(const Node& node, uint64_t offset, uint64_t size) const;
  static void put(Node& node, Bytes& target, const Write& write);

  void drop_cache(Node& node, bool is_open);
  Bytes survive(const Node& node);
  void damage_block(std::span<uint8_t> block, uint64_t begin, const std::vector<const Write*>& writes);

  Status file_write(const Handle& file, uint64_t offset, ByteSpan bytes);
  Status file_sync(const Handle& file);
  Result<size_t> file_read(const Handle& file, uint64_t offset, std::span<uint8_t> out);
  Result<uint64_t> file_size(const Handle& file);

  mutable std::mutex mutex_;  // protects every member below
  std::mt19937_64 random_;
  uint64_t tear_size_;  // the bytes that this drive writes at once
  uint64_t life_ = 1;   // goes up at each power cut or kill; older file objects then fail
  uint64_t operations_ = 0;
  uint64_t reads_ = 0;
  std::set<uint64_t> crash_at_;
  std::set<uint64_t> fail_at_;
  std::set<uint64_t> fail_read_at_;
  uint64_t capacity_ = UINT64_MAX;
  bool stopped_ = false;
  Names names_now_;
  Names names_durable_;
  std::vector<NameChange> changes_;  // since the last sync of their folder, in order
  std::vector<FreedSpace> freed_;    // removed files whose space is not free yet
  NodePtr removed_;                  // the last removed file; its bytes are still on the drive
  std::set<std::string> unreadable_;
  std::set<NodePtr> locks_;  // the LOCK files that somebody holds
  std::vector<std::string> trace_;
};

class SimClock final : public Clock {
 public:
  uint64_t wall_ms() override { return wall_.load(); }
  uint64_t steady_ms() override { return steady_.load(); }
  void advance(uint64_t ms);
  // Somebody sets the clock of the machine, forward or back. The steady clock does not notice.
  void jump_wall(int64_t ms);

 private:
  // Two different starts, so that a mix-up of the two clocks shows.
  std::atomic<uint64_t> wall_{1'800'000'000'000};
  std::atomic<uint64_t> steady_{5'000'000};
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
