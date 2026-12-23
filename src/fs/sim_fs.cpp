// The names of the simulated disk: creating, renaming, removing, listing, and syncing a folder.
#include "fs/sim_fs.h"

#include <algorithm>

#include "base/plant.h"
#include "fs/look_lock.h"
#include "fs/sim_file.h"

namespace vw {

class SimLock final : public FolderLock {
 public:
  SimLock(SimFs& fs, uint64_t life, SimFs::NodePtr node, std::string path)
      : fs_(fs), life_(life), node_(std::move(node)), path_(std::move(path)) {}
  ~SimLock() override {
    std::lock_guard guard(fs_.mutex_);
    if (life_ == fs_.life_) fs_.locks_.erase(node_);
  }

  // It is no operation: it has no number and is not in the trace.
  Status still_here() const override {
    std::lock_guard guard(fs_.mutex_);
    if (fs_.stopped_ || life_ != fs_.life_) return fs_.stopped_error();
    const auto now = fs_.names_now_.find(path_);
    if (now != fs_.names_now_.end() && now->second == node_) return {};
    return {Code::kIoError, "another file is now at " + path_ + ", or none"};
  }

 private:
  SimFs& fs_;
  uint64_t life_;
  SimFs::NodePtr node_;
  std::string path_;
};

SimFs::SimFs(uint64_t seed) : random_(seed) {
  tear_size_ = coin() || VW_PLANT("fs.sim_small_blocks_only") ? 512 : kBlockSize;
}
SimFs::~SimFs() = default;

uint64_t SimFs::pick(uint64_t bound) { return bound <= 1 ? 0 : random_() % bound; }

Status SimFs::stopped_error() const { return {Code::kIoError, "simulated disk: the machine has stopped"}; }

Status SimFs::error_of(Step step, const std::string& what) const {
  switch (step) {
    case Step::kGo: return {};
    case Step::kCrash: return stopped_error();
    case Step::kFail: return {Code::kIoError, "simulated error: " + what};
    case Step::kFull: return {Code::kResourceExhausted, "simulated full disk: " + what};
  }
  return {};
}

SimFs::Step SimFs::begin(const std::string& what) {
  ++operations_;
  trace_.push_back(std::to_string(operations_) + " " + what);
  if (crash_at_.contains(operations_)) {
    stopped_ = true;
    return Step::kCrash;
  }
  return fail_at_.contains(operations_) ? Step::kFail : Step::kGo;
}

// Some file systems never write over old data, not even in a folder (APFS, btrfs). When they are
// full, they can refuse every change, also a remove.
SimFs::Step SimFs::begin_name_change(const std::string& what) {
  const Step step = begin(what);
  if (step != Step::kGo || !is_full() || VW_PLANT("fs.sim_full_disk_refuses_only_growth") || coin()) return step;
  VW_PROBE("fs.sim_full_disk_refused_a_name");
  return Step::kFull;
}

Status SimFs::begin_read(const std::string& what) {
  if (stopped_) return stopped_error();
  ++reads_;
  return fail_read_at_.contains(reads_) ? Status(Code::kIoError, "simulated read error: " + what) : Status();
}

bool SimFs::is_folder(const Names& names, const std::string& path) {
  if (path == "." || path == "/") return true;
  const auto it = names.find(path);
  return it != names.end() && it->second->folder;
}

Status SimFs::need_folder(const std::string& path) const {
  if (is_folder(names_now_, path)) return {};
  if (names_now_.contains(path)) return {Code::kIoError, path + " is a file, not a folder"};
  VW_TRY(need_folder(parent_folder(path)));  // a file further up is the same mistake
  return {Code::kNotFound, path + " does not exist"};
}

void SimFs::apply(Names& names, const NameChange& change) {
  if (change.node == nullptr) {
    names.erase(change.name);
  } else {
    names[change.name] = change.node;
  }
}

// Changes a name for everybody who looks, and keeps the change for the next folder sync.
void SimFs::set_name(const std::string& path, const NodePtr& node) {
  const auto it = names_now_.find(path);
  const NodePtr old = it == names_now_.end() ? nullptr : it->second;
  changes_.push_back({path, node});
  apply(names_now_, changes_.back());
  if (old == nullptr) return;
  if (std::ranges::any_of(names_now_, [&](const auto& item) { return item.second == old; })) return;
  if (!old->cache.empty()) removed_ = old;
  if (VW_PLANT("fs.sim_space_back_at_once")) return;
  const auto blocks = static_cast<uint64_t>(std::ranges::count(old->blocks, true));
  freed_.push_back({parent_folder(path), blocks, UINT64_MAX});
}

Result<std::unique_ptr<File>> SimFs::create_node(const std::string& path, bool replace) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  VW_TRY(need_folder(parent_folder(path)));
  const bool exists = names_now_.contains(path);
  if (exists && !replace) return Status(Code::kAlreadyExists, path + " exists");
  if (is_folder(names_now_, path)) return Status(Code::kIoError, path + " is a folder");
  const Step step = begin_name_change("create " + path);
  // The real disk removes the old file and then creates the new one. A crash can come before,
  // between or after these two steps, and an error in both.
  const uint64_t steps_done = step == Step::kGo ? 2 : pick(step == Step::kCrash ? 3 : 2);
  if (exists && steps_done >= 1) set_name(path, nullptr);
  if (steps_done < 2) return error_of(step, "create " + path);
  const NodePtr node = std::make_shared<Node>();
  set_name(path, node);
  if (step == Step::kCrash) return stopped_error();
  return std::unique_ptr<File>(std::make_unique<SimFile>(*this, SimFs::Handle{life_, node, path, true}));
}

Result<std::unique_ptr<File>> SimFs::create(const std::string& path) { return create_node(path, false); }
Result<std::unique_ptr<File>> SimFs::create_or_replace(const std::string& path) { return create_node(path, true); }

Result<std::unique_ptr<File>> SimFs::open_read(const std::string& path) {
  std::lock_guard guard(mutex_);
  VW_TRY(begin_read("open " + path));
  VW_TRY(need_folder(parent_folder(path)));
  if (is_folder(names_now_, path)) return damaged(path + " is not a normal file");
  const auto it = names_now_.find(path);
  if (it == names_now_.end()) return Status(Code::kNotFound, path + " does not exist");
  return std::unique_ptr<File>(std::make_unique<SimFile>(*this, SimFs::Handle{life_, it->second, path, false}));
}

Status SimFs::rename(const std::string& from, const std::string& to) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  VW_TRY(need_folder(parent_folder(from)));
  const auto it = names_now_.find(from);
  if (it == names_now_.end()) return {Code::kNotFound, from + " does not exist"};
  VW_TRY(need_folder(parent_folder(to)));
  if (it->second->folder || is_folder(names_now_, to)) return {Code::kIoError, "the simulated disk renames only files"};
  const std::string what = "rename " + from + " to " + to;
  const Step step = begin_name_change(what);
  if (step != Step::kGo && (step != Step::kCrash || coin())) return error_of(step, what);
  const NodePtr node = it->second;
  const auto target = names_now_.find(to);
  // For two names of one file, the standard asks for "do nothing and report success".
  if (target == names_now_.end() || target->second != node) {
    set_name(to, node);
    set_name(from, nullptr);
  }
  return error_of(step, what);
}

Status SimFs::remove(const std::string& path) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  VW_TRY(need_folder(parent_folder(path)));
  if (is_folder(names_now_, path)) return {Code::kIoError, path + " is a folder"};
  if (!names_now_.contains(path)) return {Code::kNotFound, path + " does not exist"};
  const Step step = begin_name_change("remove " + path);
  if (step == Step::kGo || (step == Step::kCrash && coin())) set_name(path, nullptr);
  return error_of(step, "remove " + path);
}

Result<std::vector<std::string>> SimFs::list(const std::string& folder) {
  std::lock_guard guard(mutex_);
  VW_TRY(begin_read("list " + folder));
  VW_TRY(need_folder(folder));
  std::vector<std::string> names;
  for (const auto& [path, node] : names_now_) {
    if (parent_folder(path) == folder) names.push_back(path.substr(path.rfind('/') + 1));  // npos + 1 is 0
  }
  return names;
}

Status SimFs::create_folder(const std::string& folder) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  if (is_folder(names_now_, folder)) return {};
  if (names_now_.contains(folder)) return {Code::kInvalidArgument, folder + " is a file, not a folder"};
  VW_TRY(need_folder(parent_folder(folder)));
  const Step step = begin_name_change("create folder " + folder);
  if (step == Step::kGo || (step == Step::kCrash && coin())) {
    const NodePtr node = std::make_shared<Node>();
    node->folder = true;
    set_name(folder, node);
  }
  return error_of(step, "create folder " + folder);
}

Status SimFs::remove_folder(const std::string& folder) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  VW_TRY(need_folder(folder));
  const auto below = names_now_.upper_bound(folder + "/");
  if (below != names_now_.end() && below->first.starts_with(folder + "/")) {
    return {Code::kIoError, folder + " is not empty"};
  }
  const Step step = begin_name_change("remove folder " + folder);
  if (step == Step::kGo || (step == Step::kCrash && coin())) set_name(folder, nullptr);
  return error_of(step, "remove folder " + folder);
}

Status SimFs::sync_folder(const std::string& folder) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  VW_TRY(need_folder(folder));
  const std::string what = "sync folder " + folder;
  const Step step = begin(what);
  if (step == Step::kCrash) return stopped_error();
  std::vector<NameChange> waiting;
  for (const NameChange& change : changes_) {
    if (parent_folder(change.name) != folder && !VW_PLANT("fs.sim_folder_sync_covers_all")) {
      waiting.push_back(change);
    } else if (step == Step::kFail && coin()) {
      // A failed sync loses the change: it is neither safe nor waiting any more.
      if (VW_PLANT("fs.sim_failed_folder_sync_repeats")) waiting.push_back(change);
      VW_PROBE("fs.sim_failed_folder_sync_lost_a_name");
    } else {
      apply(names_durable_, change);
    }
  }
  changes_ = std::move(waiting);
  if (step == Step::kFail) return error_of(step, what);
  for (FreedSpace& freed : freed_) {
    if (freed.folder != folder || freed.until != UINT64_MAX) continue;
    freed.until = coin() ? 0 : calls() + 1 + pick(20);
    if (freed.until != 0 && freed.blocks > 0) VW_PROBE("fs.sim_space_came_back_late");
  }
  std::erase_if(freed_, [&](const FreedSpace& freed) { return freed.until <= calls(); });
  return {};
}

Result<uint64_t> SimFs::free_space(const std::string& folder) {
  std::lock_guard guard(mutex_);
  VW_TRY(begin_read("free space of " + folder));
  if (!need_folder(folder).ok()) return Status(Code::kIoError, "free space of " + folder + ": the folder is gone");
  return free_bytes();
}

Result<std::unique_ptr<FolderLock>> SimFs::lock(const std::string& folder, const std::string& note) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  if (!VW_PLANT("fs.sim_lock_needs_no_folder")) VW_TRY(need_folder(folder));
  const std::string path = join_path(folder, "LOCK");
  if (is_folder(names_now_, path)) return Status(Code::kIoError, path + " is a folder");
  if (names_now_.contains(path) && locks_.contains(names_now_.at(path))) {
    const std::string owner(as_text(names_now_.at(path)->cache));
    return Status(Code::kLocked, folder + " is open in another process (" + owner + ")");
  }
  if ((note == kLookNote && !VW_PLANT("fs.look_lock_writes")) || (note.empty() && VW_PLANT("fs.empty_note_only_looks"))) {
    if (!names_now_.contains(path)) return Status(Code::kNotFound, path + " does not exist");
    const NodePtr node = names_now_.at(path);
    locks_.insert(node);
    return std::unique_ptr<FolderLock>(std::make_unique<SimLock>(*this, life_, node, path));
  }
  // Two steps: create the file if it is missing, then write the note.
  const Step step = begin_name_change("lock " + folder);
  if (step != Step::kGo && coin()) return error_of(step, "lock " + folder);
  if (!names_now_.contains(path)) set_name(path, std::make_shared<Node>());
  if (step != Step::kGo) return error_of(step, "lock " + folder);
  const NodePtr node = names_now_.at(path);
  if (room_for(*node, 0, note.size()) < note.size()) return error_of(Step::kFull, "lock " + folder);
  // The file is emptied first, so the waiting writes of an earlier owner are gone.
  const ByteSpan bytes = as_bytes(note);
  node->pending.assign(1, {0, Bytes(bytes.begin(), bytes.end())});
  node->cache.clear();
  put(*node, node->cache, node->pending.back());
  locks_.insert(node);
  return std::unique_ptr<FolderLock>(std::make_unique<SimLock>(*this, life_, node, path));
}

}  // namespace vw
