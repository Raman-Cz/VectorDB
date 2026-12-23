#include "engine/backup.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "base/plant.h"
#include "engine/check.h"
#include "engine/no_throw.h"
#include "engine/target_folder.h"
#include "wal/layout.h"
#include "wal/wal.h"

namespace vw {
namespace {

constexpr uint64_t kPiece = uint64_t{1} << 20;

class Backup {
 public:
  Backup(Shared& shared, TargetFolder& target) : shared_(shared), fs_(shared.outside.fs), target_(target) {}

  // The copy is like a closed database: its newest log ends with a seal, and its manifest knows that.
  // So an open notices if the end of this log is missing. The seal is not for the source: a failed
  // write there, for example on a full disk, would stop the source.
  static FileHold content_of_copy(const FileHold& hold) {
    store::Manifest manifest = hold.manifest();
    std::vector<LogPart> logs = hold.logs();
    if (!VW_PLANT("engine.copy_does_not_know_its_last_group")) ++manifest.durable_group;
    logs.back().bytes += kBlockSize;
    return {std::make_shared<HeldNames>(), std::move(manifest), std::move(logs), hold.seq()};
  }

  Status copy(const FileHold& hold, const FileHold& in_copy) {
    if (VW_PLANT("engine.backup_manifest_first")) VW_TRY(store::publish_manifest(fs_, target_.path(), in_copy.manifest()));
    VW_ASSIGN(const Bytes seal, make_seal(hold));
    for (const LogPart& log : hold.logs()) {
      const bool whole = VW_PLANT("engine.backup_copies_whole_log");
      const bool newest = log.number == hold.logs().back().number;
      VW_TRY(copy_file(wal::log_name(log.number), whole ? std::nullopt : std::optional(log.bytes), newest ? ByteSpan(seal) : ByteSpan()));
    }
    for (const std::string& name : hold.data_files()) VW_TRY(copy_file(name, std::nullopt, {}));
    if (!VW_PLANT("engine.backup_names_not_synced")) VW_TRY(fs_.sync_folder(target_.path()).with_context("sync " + target_.path()));
    // Last: until now, no open accepts the folder.
    return store::publish_manifest(fs_, target_.path(), in_copy.manifest()).with_context("write the manifest of the copy");
  }

  // The check of an open database: every byte, one segment at a time, in the memory budget of the
  // source. An open would hold all rows in memory a second time. The first open of the copy replays
  // the log.
  Status check(const FileHold& in_copy) const {
    if (VW_PLANT("engine.backup_not_checked")) return {};
    Options options = shared_.options;
    options.manual = true;  // no threads
    Shared copy(shared_.outside, target_.path(), options, VW_PLANT("engine_memory.copy_has_its_own_budget") ? nullptr : shared_.budget);
    copy.database_id = shared_.database_id;
    copy.key = shared_.key;
    return check_files(copy, in_copy).with_context("the check of the copy");
  }

 private:
  // The seal behind the last group of the newest log.
  Result<Bytes> make_seal(const FileHold& hold) const {
    const store::Manifest& manifest = hold.manifest();
    const LogPart& log = hold.logs().back();
    const wal::Identity identity{manifest.database_id, manifest.secret};
    const std::string name = wal::log_name(log.number);
    VW_ASSIGN(const auto file, fs_.open_read(join_path(shared_.folder, name)));
    Bytes block(kBlockSize);
    VW_TRY(read_exact(*file, 0, block).with_context("read " + name));
    const auto parsed = wal::parse_file_header(block, identity, log.number);
    if (parsed.state != wal::ParsedFileHeader::State::kValid) return damaged(name + ": the header is wrong: " + parsed.problem);
    if (VW_PLANT("engine.copy_without_clean_end")) return Bytes(kBlockSize);
    const uint64_t last = manifest.durable_group;
    const wal::GroupHeader header = {.count = 0, .epoch = parsed.header.epoch, .group = last + 1, .first_seq = hold.seq() + 1,
                                     .durable_group = last, .time_ms = shared_.outside.clock.wall_ms()};
    return wal::make_group(identity, {log.number, log.bytes}, header, {});
  }

  // The target can be on the disk of the database. The space that the database keeps free for itself
  // is not for a backup.
  Status check_space(uint64_t bytes) const {
    VW_ASSIGN(const uint64_t available, fs_.free_space(target_.path()));
    const uint64_t kept = VW_PLANT("engine.backup_takes_last_space") ? 0 : shared_.options.min_free_disk;
    if (available >= kept && available - kept >= bytes) return {};
    return {Code::kResourceExhausted, "the disk of " + target_.path() + " has only " + std::to_string(available) + " bytes free"};
  }

  // Copies the first `bytes` bytes, or the whole file. Then it writes `end_part`.
  Status copy_file(const std::string& name, std::optional<uint64_t> bytes, ByteSpan end_part) {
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
    if (!end_part.empty()) {
      VW_TRY(check_space(end_part.size()));
      VW_TRY(out->write_at(end, end_part).with_context("write " + to));
    }
    if (VW_PLANT("engine.backup_file_not_synced")) return {};
    return out->sync(SyncKind::kFull).with_context("sync " + to);
  }

  Shared& shared_;
  Fs& fs_;
  TargetFolder& target_;
};

}  // namespace

Status backup_files(Shared& shared, std::shared_ptr<const FileHold> hold, const std::string& target) {
  VW_ASSIGN(TargetFolder folder, TargetFolder::claim(shared.outside.fs, shared.folder, target));
  Backup backup(shared, folder);
  const Status status = no_throw([&] {
    const FileHold in_copy = Backup::content_of_copy(*hold);
    VW_TRY(backup.copy(*hold, in_copy));
    hold.reset();  // the check can take long, and it does not read the source
    return backup.check(in_copy);
  });
  if (status.ok()) return status;
  if (VW_PLANT("engine.backup_fault_stops_source")) shared.health.stop_writing(status);
  return folder.give_up(status.with_context("no backup was made"));
}

}  // namespace vw
