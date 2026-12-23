// The log: every change is here first.
// Promise: after sync() returns ok, all groups that were appended before survive a power cut.
// read_logs() returns exactly the groups that can be trusted, or refuses when confirmed data is
// damaged. It never changes the disk.
// Design: docs/DESIGN.md section 5.
//
// This module knows groups, not requests: a payload is bytes to it.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "base/bytes.h"
#include "base/status.h"
#include "fs/fs.h"

namespace vw::wal {

inline constexpr uint64_t kMaxPayload = (uint64_t{64} << 20) + (uint64_t{1} << 20);
// The largest size of a log file. The engine starts a new file long before. The limit keeps the
// time of an open short if somebody puts a huge file with holes into the folder.
inline constexpr uint64_t kMaxLogSize = uint64_t{16} << 30;

using Id16 = std::array<uint8_t, 16>;

// What binds a log to its database. Both values come from the manifest, and each log header has a copy.
struct Identity {
  Id16 database_id;
  Id16 secret;  // the key for the proof in each group; never shown to a client
  friend bool operator==(const Identity&, const Identity&) = default;
};

struct GroupHeader {
  uint32_t count = 0;          // requests; 0 means a seal
  uint64_t epoch = 0;
  uint64_t group = 0;
  uint64_t first_seq = 0;
  uint64_t durable_group = 0;  // every group up to this one was safe when this one was written
  uint64_t time_ms = 0;        // wall clock
};

// "<number with 8 digits or more>.wal", and back. Other names give 0.
std::string log_name(uint64_t number);
uint64_t log_number(const std::string& name);

// One log file. Only the committer uses it, so there is no locking.
class LogWriter {
 public:
  // The first log after an open: create the file (it must not exist), write the header, sync the
  // file, sync the folder. For every later log use rotate().
  // Error kResourceExhausted: the disk was full before the header was written, and no new file is
  // left. After any other error the engine must stop.
  // A full disk can also refuse to remove the new file. Then the file stays, and the error is
  // kIoError: a log that is left over could hide confirmed groups later.
  static Result<LogWriter> create(Fs& fs, const std::string& folder, const Identity& identity, uint64_t number,
                                  uint64_t epoch, uint64_t first_group);

  // Starts the next log file. The secret, the epoch and the next group number come from this log.
  // The new header is a proof that every group of this log was synced. So the call refuses with
  // kInternal, and changes nothing, while this log has groups that are not synced.
  // `number` must be higher than the number of this log.
  // After success, this log takes no more groups. The errors are those of create(): only after
  // kResourceExhausted, or a refusal before the disk was touched, can this log go on.
  Result<LogWriter> rotate(Fs& fs, const std::string& folder, uint64_t number);

  // Writes one group on a block boundary. It is safe only after sync(). Returns its number.
  // `count` is at least 1. A full disk gives kIoError, because a part of the group can be written.
  // kResourceExhausted: there was no memory for a copy of the group. Nothing has changed, and the log
  // goes on. seal() can give this too, after its first sync.
  // A group that does not fit below kMaxLogSize is kInternal: the engine must rotate before that.
  Result<uint64_t> append(uint32_t count, uint64_t first_seq, uint64_t time_ms, ByteSpan payload);
  // Makes every appended group safe. Does nothing if all of them are safe.
  Status sync();
  // Sync, one empty group, sync. Does nothing if the last group is already a seal.
  Status seal(uint64_t next_seq, uint64_t time_ms);

  uint64_t number() const { return number_; }
  uint64_t next_group() const { return next_group_; }
  uint64_t durable_group() const { return durable_group_; }
  bool has_unsynced() const { return durable_group_ + 1 != next_group_; }
  uint64_t size() const { return offset_; }
  // The end of the last complete group. After a failed write it is below size().
  uint64_t complete_size() const { return complete_size_; }

 private:
  LogWriter() = default;
  Status usable() const;
  Status refuse(Status mistake);
  Result<uint64_t> write_group(GroupHeader header, ByteSpan payload);
  std::unique_ptr<File> file_;
  Identity identity_{};
  uint64_t number_ = 0;
  uint64_t epoch_ = 0;
  uint64_t next_group_ = 0;
  uint64_t durable_group_ = 0;  // first_group - 1 for a new file: the older ones are safe
  uint64_t offset_ = 0;
  uint64_t complete_size_ = 0;
  bool last_is_seal_ = false;
  bool failed_ = false;  // after any error every later call fails, and also after a rotation
};

struct LogReport {
  uint64_t groups = 0;         // valid groups, seals included
  uint64_t next_group = 0;     // one above the last valid group
  uint64_t last_epoch = 0;     // highest epoch in a valid file header, dropped files included
  std::string last_epoch_file;  // the file with that header
  uint64_t last_number = 0;    // highest number of a log file in the folder, valid or not
  // A torn end that was dropped. Empty name: nothing was dropped.
  std::string dropped_file;
  uint64_t dropped_at = 0;
  uint64_t dropped_bytes = 0;  // in this file and all later ones, without zeros at the end
  // The newest file ends with a seal, as a close leaves it. If not, nothing can show whether the end
  // of the file is missing. False also if the newest file was ignored because of its header.
  bool clean_end = false;
};

// Reads all logs from `oldest_number` on, in order, and calls `apply` for each valid group.
// The proof of damage can come after `apply` has seen the groups before it. After an error the
// caller must throw away everything that `apply` has built.
// `safe_group` comes from the manifest: every group up to it was synced once.
// Error kDamaged: confirmed data is damaged, the oldest log is missing, groups are missing, or a
// log is larger than kMaxLogSize.
// Error kIoError: a read failed. An unreadable log is never treated as a short log.
// An error from `apply` ends the reading and is returned.
Result<LogReport> read_logs(Fs& fs, const std::string& folder, const Identity& identity, uint64_t oldest_number,
                            uint64_t first_group, uint64_t safe_group,
                            const std::function<Status(const GroupHeader&, ByteSpan payload)>& apply);

}  // namespace vw::wal
