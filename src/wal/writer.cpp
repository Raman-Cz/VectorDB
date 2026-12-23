// LogWriter. Each function sets `failed_` before it touches the disk and clears it only at the end.
// No early return can then leave a writer that goes on after an error.
#include <new>
#include <utility>

#include "base/plant.h"
#include "wal/layout.h"
#include "wal/wal.h"

namespace vw::wal {
namespace {

// The code kResourceExhausted promises "nothing changed". After a write that failed in the middle
// this is not true, so a full disk gets the code of every other disk error.
Status write_error(const Status& status, const std::string& name) {
  const Code code = status.code() == Code::kResourceExhausted ? Code::kIoError : status.code();
  return Status(code, status.message()).with_context("write a group to " + name);
}

}  // namespace

Result<LogWriter> LogWriter::create(Fs& fs, const std::string& folder, const Identity& identity, uint64_t number,
                                    uint64_t epoch, uint64_t first_group) {
  if (number == 0) return invalid("a log file needs a number above 0");
  if (first_group == 0) return invalid("the first group number must be above 0");
  if (first_group > kLastGroup) return invalid("no group number is left");
  const std::string name = log_name(number);
  const std::string path = join_path(folder, name);
  LogWriter log;
  VW_ASSIGN(log.file_, fs.create(path));
  const Status written = log.file_->write_at(0, make_file_header(identity, {number, epoch, first_group}));
  if (written.code() == Code::kResourceExhausted) {
    // The name can come back after a power cut. Its header is then incomplete, so a reader ignores it.
    log.file_.reset();
    const Status removed = fs.remove(path);
    if (!removed.ok()) return Status(Code::kIoError, "remove " + name + " after a full disk: " + removed.message());
    return written.with_context("create " + name);
  }
  if (!written.ok()) return written.with_context("create " + name);
  if (!VW_PLANT("wal.header_not_synced")) VW_TRY(log.file_->sync(SyncKind::kData).with_context("create " + name));
  if (!VW_PLANT("wal.folder_not_synced")) VW_TRY(fs.sync_folder(folder).with_context("create " + name));
  log.identity_ = identity;
  log.number_ = number;
  log.epoch_ = epoch;
  log.next_group_ = first_group;
  log.durable_group_ = first_group - 1;
  log.offset_ = log.complete_size_ = kBlockSize;
  return log;
}

Result<LogWriter> LogWriter::rotate(Fs& fs, const std::string& folder, uint64_t number) {
  VW_TRY(usable());
  if (number <= number_) return invalid(log_name(number) + " cannot follow " + log_name(number_));
  if (has_unsynced() && !VW_PLANT("wal.old_log_not_synced_at_rotation")) {
    return Status(Code::kInternal, log_name(number_) + " has groups that are not synced, so no new log can start");
  }
  failed_ = !VW_PLANT("wal.old_log_goes_on_after_a_rotation");
  Result<LogWriter> next = create(fs, folder, identity_, number, epoch_, next_group_);
  // Without space, no new file exists. After any other error it can exist, and its header says that
  // this log is complete.
  if (next.status().code() == Code::kResourceExhausted) failed_ = false;
  return next;
}

Status LogWriter::usable() const {
  if (!failed_) return {};
  return {Code::kReadOnly, log_name(number_) + " takes no more groups: an earlier call failed, or a newer log follows it"};
}

Result<uint64_t> LogWriter::append(uint32_t count, uint64_t first_seq, uint64_t time_ms, ByteSpan payload) {
  VW_TRY(usable());
  if (count == 0) return refuse(invalid("a group needs at least one request"));
  return write_group({.count = count, .first_seq = first_seq, .time_ms = time_ms}, payload);
}

// A request that can never work is a mistake of the engine. After it, the log takes no more groups.
Status LogWriter::refuse(Status mistake) {
  failed_ = true;
  return mistake;
}

Result<uint64_t> LogWriter::write_group(GroupHeader header, ByteSpan payload) {
  if (payload.size() > kMaxPayload) {
    return refuse({Code::kTooLarge, "a group has " + std::to_string(payload.size()) + " bytes, the limit is " +
                                        std::to_string(kMaxPayload)});
  }
  if (next_group_ > kLastGroup) return refuse({Code::kInternal, "no group number is left"});
  if (round_up_to_block(kGroupHeaderSize + payload.size()) > kMaxLogSize - offset_ && !VW_PLANT("wal.writer_has_no_largest_size")) {
    return refuse({Code::kInternal, log_name(number_) + " is full: a log has at most " + std::to_string(kMaxLogSize) + " bytes"});
  }
  header.epoch = epoch_;
  header.group = next_group_;
  header.durable_group = durable_group_ + (VW_PLANT("wal.durable_group_too_high") ? 1 : 0);
  const uint64_t at = offset_;
  Bytes group;
  try {
    group = make_group(identity_, {number_, at}, header, payload);  // a copy of the whole payload
  } catch (const std::bad_alloc&) {
    if (VW_PLANT("wal.offset_moves_without_a_write")) offset_ += kBlockSize;
    return Status(Code::kResourceExhausted, "out of memory");  // nothing has changed yet
  }
  failed_ = !VW_PLANT("wal.goes_on_after_failed_write");
  // Before the write: a group that was written in part has used up its place and its number.
  offset_ += group.size();
  ++next_group_;
  last_is_seal_ = header.count == 0;
  const Status written = file_->write_at(at, group);
  if (!written.ok()) return write_error(written, log_name(number_));
  complete_size_ = offset_;
  failed_ = false;
  return header.group;
}

Status LogWriter::sync() {
  VW_TRY(usable());
  if (!has_unsynced()) return {};
  failed_ = !VW_PLANT("wal.goes_on_after_failed_sync");
  // Only groups that were complete before the sync starts are safe after it.
  const uint64_t complete = next_group_ - 1;
  VW_TRY(file_->sync(SyncKind::kData).with_context("sync " + log_name(number_)));
  durable_group_ = complete;
  failed_ = false;
  return {};
}

Status LogWriter::seal(uint64_t next_seq, uint64_t time_ms) {
  VW_TRY(usable());
  if (last_is_seal_) return {};
  VW_TRY(sync());
  if (VW_PLANT("wal.no_seal_group")) return {};
  VW_TRY(write_group({.count = 0, .first_seq = next_seq, .time_ms = time_ms}, {}).status());
  return sync();
}

}  // namespace vw::wal
