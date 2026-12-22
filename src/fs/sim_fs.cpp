#include "fs/sim_fs.h"

#include <algorithm>

namespace vw {

namespace {
constexpr uint64_t kSector = 512;  // the unit that a disk writes at once
}

class SimFile final : public File {
 public:
  SimFile(SimFs& fs, uint64_t life, SimFs::NodePtr node, std::string path)
      : fs_(fs), life_(life), node_(std::move(node)), path_(std::move(path)) {}
  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
    return fs_.file_read(life_, node_, path_, offset, out);
  }
  Status write_at(uint64_t offset, ByteSpan bytes) override {
    return fs_.file_write(life_, node_, path_, offset, bytes);
  }
  Status sync(SyncKind) override { return fs_.file_sync(life_, node_, path_); }
  Result<uint64_t> size() override { return fs_.file_size(life_, node_); }

 private:
  SimFs& fs_;
  uint64_t life_;
  SimFs::NodePtr node_;
  std::string path_;
};

class SimLock final : public FolderLock {
 public:
  SimLock(SimFs& fs, uint64_t life, std::string folder) : fs_(fs), life_(life), folder_(std::move(folder)) {}
  ~SimLock() override {
    std::lock_guard guard(fs_.mutex_);
    if (life_ == fs_.life_) fs_.locks_.erase(folder_);
  }

 private:
  SimFs& fs_;
  uint64_t life_;
  std::string folder_;
};

SimFs::SimFs(uint64_t seed) : random_(seed), folders_now_{".", "/"}, folders_durable_{".", "/"} {}
SimFs::~SimFs() = default;

uint64_t SimFs::pick(uint64_t bound) { return bound <= 1 ? 0 : random_() % bound; }

Status SimFs::stopped_error() const { return {Code::kIoError, "simulated disk: the machine has stopped"}; }

SimFs::Step SimFs::begin(const std::string& what) {
  ++operations_;
  trace_.push_back(std::to_string(operations_) + " " + what);
  if (operations_ == crash_at_) {
    stopped_ = true;
    return Step::kCrash;
  }
  if (operations_ == fail_sync_at_ || operations_ == fail_write_at_) return Step::kFail;
  return Step::kGo;
}

uint64_t SimFs::used_bytes() const {
  uint64_t total = 0;
  for (const auto& [name, node] : names_now_) total += node->cache.size();
  return total;
}

void SimFs::apply(Bytes& target, const Write& write, uint64_t limit) {
  const uint64_t count = std::min<uint64_t>(write.bytes.size(), limit);
  if (count == 0) return;
  if (target.size() < write.offset + count) target.resize(write.offset + count);
  std::copy_n(write.bytes.begin(), count, target.begin() + static_cast<std::ptrdiff_t>(write.offset));
}

// The content of a file after a power cut. Each sector that has unsynced writes becomes, by
// chance: old, any version in between, new, torn in the middle, or garbage.
Bytes SimFs::survive(const Node& node) {
  if (node.pending.empty()) return node.durable;
  uint64_t end = node.durable.size();
  for (const Write& w : node.pending) end = std::max<uint64_t>(end, w.offset + w.bytes.size());
  Bytes result = node.durable;
  result.resize(end);
  std::map<uint64_t, std::vector<const Write*>> by_sector;
  for (const Write& w : node.pending) {
    if (w.bytes.empty()) continue;
    for (uint64_t s = w.offset / kSector; s <= (w.offset + w.bytes.size() - 1) / kSector; ++s) by_sector[s].push_back(&w);
  }
  // Half of the time the whole file shares one fate. Pure per-sector chance would almost never
  // produce "everything arrived" or "nothing arrived" for a large write.
  const uint64_t fate = pick(4);  // 0 = all new, 1 = all old, 2 and 3 = by sector
  for (const auto& [sector, writes] : by_sector) {
    const uint64_t begin = sector * kSector;
    const uint64_t stop = std::min(begin + kSector, end);
    uint64_t versions = fate == 0 ? writes.size() : fate == 1 ? 0 : pick(writes.size() + 1);
    const bool torn = fate >= 2 && versions < writes.size() && pick(8) == 0;
    const bool garbage = fate >= 2 && pick(32) == 0;
    if (garbage) {
      for (uint64_t i = begin; i < stop; ++i) result[i] = static_cast<uint8_t>(random_());
      continue;
    }
    const uint64_t torn_end = torn ? begin + 1 + pick(kSector - 1) : stop;
    if (torn) ++versions;
    for (uint64_t v = 0; v < versions; ++v) {
      const Write& w = *writes[v];
      const uint64_t from = std::max(begin, w.offset);
      const uint64_t last_stop = v + 1 == versions ? std::min(stop, torn_end) : stop;
      const uint64_t to = std::min<uint64_t>(last_stop, w.offset + w.bytes.size());
      for (uint64_t i = from; i < to; ++i) result[i] = w.bytes[i - w.offset];
    }
  }
  // The file length is separate information. It can be old while the content is new.
  if (end > node.durable.size() && fate != 0) {
    const uint64_t extra = end - node.durable.size();
    const uint64_t choice = pick(3);
    if (choice == 0) result.resize(node.durable.size());
    if (choice == 1) result.resize(node.durable.size() + pick(extra + 1));
  }
  return result;
}

void SimFs::persist_random_part(Node& node) {
  node.durable = survive(node);
  node.pending.clear();
}

void SimFs::power_cut() {
  std::lock_guard guard(mutex_);
  ++life_;
  stopped_ = false;
  crash_at_ = fail_sync_at_ = fail_write_at_ = 0;
  locks_.clear();
  trace_.push_back("-- power cut");
  // Folders first: a folder that was never synced into its parent may be gone with all its files.
  std::set<std::string> folders = folders_durable_;
  for (const std::string& f : folders_now_) {
    if (!folders_durable_.contains(f) && coin()) folders.insert(f);
  }
  std::map<std::string, NodePtr> names = names_durable_;
  const uint64_t fate = pick(4);  // 0 = every change arrived, 1 = none, 2 and 3 = by change
  for (const NameChange& change : name_changes_) {
    const bool happened = fate == 0 || (fate >= 2 && coin());
    if (!happened) continue;
    if (!change.from.empty()) names.erase(change.from);
    if (change.node == nullptr) {
      names.erase(change.name);
    } else {
      names[change.name] = change.node;
    }
  }
  std::erase_if(names, [&](const auto& item) { return !folders.contains(parent_folder(item.first)); });
  // One file can have two names here (a rename that half arrived), so each file is cut once.
  std::map<Node*, NodePtr> survivors;
  for (auto& [name, node] : names) {
    NodePtr& fresh = survivors[node.get()];
    if (fresh == nullptr) {
      fresh = std::make_shared<Node>();
      fresh->durable = survive(*node);
      fresh->cache = fresh->durable;
    }
    node = fresh;
  }
  names_now_ = names;
  names_durable_ = names;
  name_changes_.clear();
  folders_now_ = folders;
  folders_durable_ = folders;
}

void SimFs::process_kill() {
  std::lock_guard guard(mutex_);
  ++life_;
  stopped_ = false;
  crash_at_ = fail_sync_at_ = fail_write_at_ = 0;
  locks_.clear();
  trace_.push_back("-- process killed");
}

Result<std::unique_ptr<File>> SimFs::create_node(const std::string& path, bool replace) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  if (!folders_now_.contains(parent_folder(path))) return Status(Code::kNotFound, "no folder for " + path);
  auto it = names_now_.find(path);
  if (it != names_now_.end() && !replace) return Status(Code::kAlreadyExists, path + " exists");
  const Step step = begin("create " + path);
  if (step == Step::kFail) return Status(Code::kIoError, "simulated create error");
  if (step == Step::kCrash && coin()) return stopped_error();
  // Emptying a file in place is a change to its content. A new node with a name change describes
  // the harder case: after a power cut, the old content may be back.
  NodePtr node = std::make_shared<Node>();
  names_now_[path] = node;
  name_changes_.push_back({path, node, ""});
  if (step == Step::kCrash) return stopped_error();
  return std::unique_ptr<File>(std::make_unique<SimFile>(*this, life_, node, path));
}

Result<std::unique_ptr<File>> SimFs::create(const std::string& path) { return create_node(path, false); }
Result<std::unique_ptr<File>> SimFs::create_or_replace(const std::string& path) { return create_node(path, true); }

Result<std::unique_ptr<File>> SimFs::open_read(const std::string& path) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  auto it = names_now_.find(path);
  if (it == names_now_.end()) return Status(Code::kNotFound, path + " does not exist");
  return std::unique_ptr<File>(std::make_unique<SimFile>(*this, life_, it->second, path));
}

Status SimFs::rename(const std::string& from, const std::string& to) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  auto it = names_now_.find(from);
  if (it == names_now_.end()) return {Code::kNotFound, from + " does not exist"};
  const Step step = begin("rename " + from + " to " + to);
  if (step == Step::kFail) return {Code::kIoError, "simulated rename error"};
  if (step == Step::kCrash && coin()) return stopped_error();
  const NodePtr node = it->second;
  names_now_.erase(it);
  names_now_[to] = node;
  name_changes_.push_back({to, node, from});
  return step == Step::kCrash ? stopped_error() : Status();
}

Status SimFs::remove(const std::string& path) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  if (!names_now_.contains(path)) return {Code::kNotFound, path + " does not exist"};
  const Step step = begin("remove " + path);
  if (step == Step::kFail) return {Code::kIoError, "simulated remove error"};
  if (step == Step::kCrash && coin()) return stopped_error();
  names_now_.erase(path);
  name_changes_.push_back({path, nullptr, ""});
  return step == Step::kCrash ? stopped_error() : Status();
}

Result<std::vector<std::string>> SimFs::list(const std::string& folder) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  if (!folders_now_.contains(folder)) return Status(Code::kNotFound, folder + " does not exist");
  std::vector<std::string> names;
  for (const auto& [name, node] : names_now_) {
    if (parent_folder(name) == folder) names.push_back(name.substr(folder.size() + 1));
  }
  return names;
}

Status SimFs::create_folder(const std::string& folder) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  if (folders_now_.contains(folder)) return {};
  const Step step = begin("create folder " + folder);
  if (step == Step::kFail) return {Code::kIoError, "simulated create error"};
  if (step == Step::kCrash && coin()) return stopped_error();
  folders_now_.insert(folder);
  return step == Step::kCrash ? stopped_error() : Status();
}

Status SimFs::sync_folder(const std::string& folder) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  const Step step = begin("sync folder " + folder);
  if (step == Step::kCrash) return stopped_error();
  std::vector<NameChange> rest;
  for (const NameChange& change : name_changes_) {
    if (parent_folder(change.name) != folder) {
      rest.push_back(change);
      continue;
    }
    // A failed sync loses the changes: they are neither safe nor waiting any more.
    if (step == Step::kFail && coin()) continue;
    if (!change.from.empty()) names_durable_.erase(change.from);
    if (change.node == nullptr) {
      names_durable_.erase(change.name);
    } else {
      names_durable_[change.name] = change.node;
    }
  }
  name_changes_ = std::move(rest);
  if (step == Step::kFail) return {Code::kIoError, "simulated folder sync error"};
  for (const std::string& f : folders_now_) {
    if (parent_folder(f) == folder) folders_durable_.insert(f);
  }
  return {};
}

Result<uint64_t> SimFs::free_space(const std::string&) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  const uint64_t used = used_bytes();
  return used >= capacity_ ? 0 : capacity_ - used;
}

Result<std::unique_ptr<FolderLock>> SimFs::lock(const std::string& folder, const std::string&) {
  std::lock_guard guard(mutex_);
  if (stopped_) return stopped_error();
  if (!locks_.insert(folder).second) return Status(Code::kLocked, folder + " is open in another process");
  return std::unique_ptr<FolderLock>(std::make_unique<SimLock>(*this, life_, folder));
}

Status SimFs::file_write(uint64_t life, const NodePtr& node, const std::string& path, uint64_t offset, ByteSpan bytes) {
  std::lock_guard guard(mutex_);
  if (stopped_ || life != life_) return stopped_error();
  const Step step = begin("write " + path + " at " + std::to_string(offset) + ", " + std::to_string(bytes.size()) + " bytes");
  Write write{offset, Bytes(bytes.begin(), bytes.end())};
  const uint64_t end = offset + bytes.size();
  const uint64_t growth = end > node->cache.size() ? end - node->cache.size() : 0;
  const uint64_t used = used_bytes();
  const bool full = growth > 0 && (used >= capacity_ || growth > capacity_ - used);
  if (step != Step::kGo || full) {
    write.bytes.resize(pick(write.bytes.size() + 1));  // only the first part arrives
    if (full) write.bytes.resize(std::min<uint64_t>(write.bytes.size(), node->cache.size() > offset ? node->cache.size() - offset : 0));
  }
  apply(node->cache, write, write.bytes.size());
  if (!write.bytes.empty()) node->pending.push_back(std::move(write));
  if (step == Step::kCrash) return stopped_error();
  if (full) return {Code::kResourceExhausted, "simulated disk is full"};
  if (step == Step::kFail) return {Code::kIoError, "simulated write error"};
  return {};
}

Status SimFs::file_sync(uint64_t life, const NodePtr& node, const std::string& path) {
  std::lock_guard guard(mutex_);
  if (stopped_ || life != life_) return stopped_error();
  const Step step = begin("sync " + path);
  if (step == Step::kCrash) return stopped_error();
  if (step == Step::kFail) {
    persist_random_part(*node);
    if (coin()) node->cache = node->durable;  // some systems show the old content again
    return {Code::kIoError, "simulated sync error"};
  }
  // Only the waiting writes become safe. After a failed sync, cache and disk can differ for ever.
  for (const Write& w : node->pending) apply(node->durable, w, w.bytes.size());
  node->pending.clear();
  return {};
}

Result<size_t> SimFs::file_read(uint64_t life, const NodePtr& node, const std::string& path, uint64_t offset,
                                std::span<uint8_t> out) {
  std::lock_guard guard(mutex_);
  if (stopped_ || life != life_) return stopped_error();
  if (unreadable_.contains(path)) return Status(Code::kIoError, "simulated read error in " + path);
  if (offset >= node->cache.size()) return size_t{0};
  const size_t n = std::min<size_t>(out.size(), node->cache.size() - offset);
  std::copy_n(node->cache.begin() + static_cast<std::ptrdiff_t>(offset), n, out.begin());
  return n;
}

Result<uint64_t> SimFs::file_size(uint64_t life, const NodePtr& node) {
  std::lock_guard guard(mutex_);
  if (stopped_ || life != life_) return stopped_error();
  return static_cast<uint64_t>(node->cache.size());
}

}  // namespace vw
