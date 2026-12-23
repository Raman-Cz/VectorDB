#include "engine/target_folder.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "base/plant.h"
#include "store/container.h"
#include "wal/wal.h"

namespace vw {
namespace {

const std::string kLockName = "LOCK";
const std::string kLockNote = "a new copy of a database";

// LOCK alone does not count. A call that was stopped at its start leaves it.
bool is_empty(const std::vector<std::string>& names) {
  return std::ranges::all_of(names, [](const std::string& name) { return name == kLockName; });
}

bool is_ours(const std::string& name) {
  return name == kLockName || name == "MANIFEST" || name == "MANIFEST.tmp" || wal::log_number(name) != 0 ||
         store::parse_name(name).number != 0;
}

}  // namespace

std::string without_last_slashes(std::string folder) {
  while (folder.size() > 1 && folder.back() == '/') folder.pop_back();
  return folder;
}

Result<TargetFolder> TargetFolder::claim(Fs& fs, const std::string& source, const std::string& target) {
  if (target.empty()) return invalid("the new folder needs a name");
  VW_ASSIGN(std::string full_target, fs.full_path(without_last_slashes(target)));
  if (VW_PLANT("engine.target_taken_with_links")) full_target = without_last_slashes(target);
  TargetFolder folder(fs, std::move(full_target));
  const std::string& path = folder.path_;
  if ((path + "/").starts_with(without_last_slashes(source) + "/")) return invalid(path + " lies inside of the database folder");
  const auto check_empty = [&]() -> Status {
    VW_ASSIGN(const std::vector<std::string> names, fs.list(path));
    if (is_empty(names) || VW_PLANT("engine.used_target_accepted")) return {};
    return {Code::kAlreadyExists, "the folder " + path + " is not empty. Choose a new one"};
  };
  const Status before = check_empty();
  folder.is_new_ = before.code() == Code::kNotFound;
  if (!folder.is_new_) VW_TRY(before);
  // Also for a folder that exists: the call refuses it if another user owns it or can write to it.
  // Such a user could replace the files of the copy.
  if (folder.is_new_ || !VW_PLANT("engine.target_owner_not_checked")) VW_TRY(fs.create_folder(path));
  auto lock = fs.lock(path, kLockNote);
  if (!lock.ok() && folder.is_new_ && !VW_PLANT("engine.locked_target_stays")) static_cast<void>(fs.remove_folder(path));  // it does nothing if somebody has files there
  VW_ASSIGN(folder.lock_, std::move(lock));
  if (!VW_PLANT("engine.target_looked_at_once")) VW_TRY(check_empty());  // now nobody else can fill it
  const Status synced = VW_PLANT("engine.target_name_not_synced") ? Status() : fs.sync_folder(parent_folder(path));
  if (!synced.ok()) return folder.give_up(synced);
  return folder;
}

Status TargetFolder::remove_all() {
  if (lock_ == nullptr) {
    // Somebody can have opened the new database in the meantime. Then the files are not ours any more.
    auto lock = fs_->lock(path_, kLockNote);
    if (lock.status().code() == Code::kLocked && !VW_PLANT("engine.new_owner_ignored")) return lock.status();
    if (lock.ok()) lock_ = std::move(lock).value();
  }
  VW_ASSIGN(const std::vector<std::string> names, fs_->list(path_));
  if (std::ranges::find(names, "MANIFEST") != names.end()) {
    // First, and safe: without it, no open accepts the other files.
    VW_TRY(fs_->remove(join_path(path_, "MANIFEST")));
    if (!VW_PLANT("engine.manifest_can_come_back")) VW_TRY(fs_->sync_folder(path_));
  }
  for (const std::string& name : names) {
    if (name != "MANIFEST" && (is_ours(name) || VW_PLANT("engine.other_files_deleted"))) VW_TRY(fs_->remove(join_path(path_, name)));
  }
  return is_new_ || VW_PLANT("engine.folder_of_user_deleted") ? fs_->remove_folder(path_) : Status();
}

Status TargetFolder::give_up(const Status& error) {
  const Status removed = VW_PLANT("engine.failed_target_stays") ? Status() : remove_all();
  lock_.reset();
  const std::string advice = removed.ok() ? ". The new files were deleted. Try again"
                                          : ". Files are left in " + path_ + ", and they are no complete copy. Delete this folder, then try again";
  return {error.code(), error.message() + advice};
}

}  // namespace vw
