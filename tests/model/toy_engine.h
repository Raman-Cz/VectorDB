// The inside of the toy engine: its files and its promises about them.
// It is a complete database that is correct by simplicity. It exists to test the checker.
// After each `disk` request it writes its whole state to a new file, syncs it, renames it to
// `state` and syncs the folder. After an `os` request it does the same without a sync, under the
// name `state.os`. The file with the higher (epoch, seq) counts, if its checksum is right.
// The names model.* are planted mistakes. The checker must notice each one.
#pragma once

#include <algorithm>
#include <map>
#include <memory>
#include <string>

#include "base/plant.h"
#include "engine/database.h"
#include "model/rules.h"
#include "model/toy_state.h"

namespace vw {

class Database::Impl {
 public:
  Impl(Env& env_in, std::string folder_in, const Options& options_in)
      : env(env_in), folder(std::move(folder_in)), options(options_in) {}

  Status open();
  Status usable() const { return closed ? invalid("the database is closed") : Status(); }
  Status writable() const;
  // A wrong request gets its own code, also if the database is read-only.
  Status accepts(const model::Codes& codes) const;
  // How many sealed memtables a real engine would have. At two of them, writes must wait.
  uint32_t waiting() const {
    const uint64_t most = VW_PLANT("model.accepts_with_two_waiting") ? 3 : 2;
    return options.manual ? static_cast<uint32_t>(std::min(most, (state.seq - flushed_seq) / 6)) : 0;
  }
  // Makes `next` safe at the given level. Any error but kOutcomeUnknown means that nothing changed.
  Status save(const toy::State& next, Durability level, const std::string& target);
  // Checks the free space, saves `next` with a new seq and makes it visible.
  Status commit(toy::State next, Durability level, bool deletes);
  Status sync_now();
  Status nothing_changed(Durability level);  // a `disk` answer covers earlier `os` writes too
  Status finish_purge();
  WriteResult answer(Durability level) const;
  Result<toy::Collection*> find(toy::State& in, const std::string& name) const;
  std::string path(const std::string& name) const { return join_path(folder, name); }

  Env& env;
  std::string folder;
  Options options;
  std::unique_ptr<FolderLock> lock;
  toy::State state;
  RecoveryReport recovery;
  uint64_t durable_seq = 0;
  uint64_t flushed_seq = 0;
  uint64_t purge_target = 0;
  bool flush_built = false;
  bool merge_wanted = false;
  bool merge_built = false;
  std::string read_only;  // the reason; empty: writes are allowed
  bool closed = false;
  Bytes late;                                     // only for model.answer_before_write
  std::map<std::string, std::vector<Row>> graves;  // only for model.dropped_rows_return

 private:
  static Status fill(File& file, const Bytes& bytes);
  Status stop_writing(const Status& cause);
};

}  // namespace vw
