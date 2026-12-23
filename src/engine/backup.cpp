#include "engine/backup.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "base/plant.h"
#include "engine/database.h"
#include "engine/no_throw.h"
#include "engine/target_folder.h"
#include "wal/wal.h"

namespace vw {
namespace {

constexpr uint64_t kPiece = uint64_t{1} << 20;

class Backup {
 public:
  Backup(Shared& shared, TargetFolder& target) : shared_(shared), fs_(shared.outside.fs), target_(target) {}

  Status copy(const FileHold& hold) {
    if (VW_PLANT("engine.backup_manifest_first")) VW_TRY(store::publish_manifest(fs_, target_.path(), hold.manifest()));
    for (const LogPart& log : hold.logs()) {
      log_bytes_ += log.bytes;
      const bool whole = VW_PLANT("engine.backup_copies_whole_log");
      VW_TRY(copy_file(wal::log_name(log.number), whole ? std::nullopt : std::optional(log.bytes)));
    }
    for (const std::string& name : hold.data_files()) VW_TRY(copy_file(name, std::nullopt));
    VW_TRY(fs_.sync_folder(target_.path()).with_context("sync " + target_.path()));
    // Last: until now, no open accepts the folder.
    return store::publish_manifest(fs_, target_.path(), hold.manifest()).with_context("write the manifest of the copy");
  }

  // The first open replays the log and writes it into segments. After it, the copy is a normal
  // database without old work.
  Status open_and_check(uint64_t seq) {
    VW_TRY(check_space(log_bytes_));
    Options options = shared_.options;
    options.manual = true;  // no threads
    options.lock_note = "check of a new backup";
    // The check needs some memory of its own. A full budget must never prevent a backup.
    if (!VW_PLANT("engine.full_budget_stops_backup")) options.memory_budget = std::max(options.memory_budget, 2 * shared_.budget->used());
    const std::string where = "the check of the copy";
    auto copy = Database::open(shared_.outside, target_.path(), options);
    if (!copy.ok()) return copy.status().with_context(where);
    const Status checked = check_copy(*copy.value(), seq);
    const Status closed = copy.value()->close();  // also after a fault, because the files go away then
    VW_TRY(checked.with_context(where));
    return closed.with_context(where);
  }

 private:
  static Status check_copy(const Database& copy, uint64_t seq) {
    if (VW_PLANT("engine.backup_not_checked")) return {};
    const Stats stats = copy.stats();
    VW_TRY(stats.error);
    if (stats.seq != seq) {
      return damaged("it ends with request " + std::to_string(stats.seq) + ", expected " + std::to_string(seq));
    }
    return copy.check();
  }

  // The target can be on the disk of the database. The space that the database keeps free for itself
  // is not for a backup.
  Status check_space(uint64_t bytes) const {
    VW_ASSIGN(const uint64_t available, fs_.free_space(target_.path()));
    const uint64_t kept = VW_PLANT("engine.backup_takes_last_space") ? 0 : shared_.options.min_free_disk;
    if (available >= kept && available - kept >= bytes) return {};
    return {Code::kResourceExhausted, "the disk of " + target_.path() + " has only " + std::to_string(available) + " bytes free"};
  }

  // Copies the first `bytes` bytes, or the whole file.
  Status copy_file(const std::string& name, std::optional<uint64_t> bytes) {
    const std::string to = join_path(target_.path(), name);
    VW_ASSIGN(const auto in, fs_.open_read(join_path(shared_.folder, name)));
    VW_ASSIGN(const uint64_t size, in->size());
    const uint64_t end = bytes.value_or(size);
    if (size < end) return damaged(name + " has " + std::to_string(size) + " bytes, but " + std::to_string(end) + " were synced");
    VW_ASSIGN(const auto out, fs_.create(to));
    Bytes piece;
    for (uint64_t at = 0; at < end; at += piece.size()) {
      piece.resize(std::min(kPiece, end - at));
      VW_TRY(check_space(piece.size()));
      VW_TRY(read_exact(*in, at, piece).with_context("read " + name));
      VW_TRY(out->write_at(at, piece).with_context("write " + to));
    }
    if (VW_PLANT("engine.backup_file_not_synced")) return {};
    return out->sync(SyncKind::kFull).with_context("sync " + to);
  }

  Shared& shared_;
  Fs& fs_;
  TargetFolder& target_;
  uint64_t log_bytes_ = 0;
};

}  // namespace

Status backup_files(Shared& shared, std::shared_ptr<const FileHold> hold, const std::string& target) {
  VW_ASSIGN(TargetFolder folder, TargetFolder::claim(shared.outside.fs, shared.folder, target));
  const uint64_t seq = hold->seq();
  Backup backup(shared, folder);
  const Status status = no_throw([&] {
    const Status copied = backup.copy(*hold);
    hold.reset();  // the check can take long, and it does not read the source
    if (!copied.ok()) return copied;
    folder.release_lock();
    return backup.open_and_check(seq);
  });
  if (status.ok()) return status;
  if (VW_PLANT("engine.backup_fault_stops_source")) shared.health.stop_writing(status);
  return folder.give_up(status.with_context("no backup was made"));
}

}  // namespace vw
