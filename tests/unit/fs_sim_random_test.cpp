// Random work on the simulated disk: one seed gives one run, what is safe stays safe, and every
// rare case really occurs.
#include "base/plant.h"
#include "fs_test_disk.h"

using namespace vw;
using namespace vw::test;

namespace {

// A program that goes on after every error. It keeps the files and the lock open, and notes every
// answer. It never touches the names that start with "db/safe".
class Program {
 public:
  Program(SimFs& fs, uint64_t seed) : fs_(fs), random_(seed) {}
  std::string answers;

  void work(int steps) {
    for (; steps > 0; --steps) step();
  }
  void set_faults() {
    for (uint64_t i = pick(4); i > 0; --i) fs_.fail_sync_at(fs_.operations() + 1 + pick(40));
    for (uint64_t i = pick(3); i > 0; --i) fs_.fail_read_at(fs_.reads() + 1 + pick(40));
    if (pick(3) == 0) fs_.crash_at(fs_.operations() + 1 + pick(60));
    fs_.set_capacity(pick(2) == 0 ? (10 + pick(30)) * kBlockSize : UINT64_MAX);
  }
  void restart() {
    pick(3) == 0 ? fs_.process_kill() : fs_.power_cut();
    files_.clear();
    lock_.reset();
  }

 private:
  uint64_t pick(uint64_t bound) { return random_() % bound; }
  void note(const Status& status) { answers += static_cast<char>('a' + static_cast<int>(status.code())); }
  std::string folder() { return pick(3) == 0 ? "db/sub" : "db"; }
  std::string name() { return join_path(folder(), std::to_string(pick(5))); }
  void keep(Result<std::unique_ptr<File>> file) {
    note(file.status());
    if (file.ok()) files_.push_back(std::move(file).value());
  }

  void step() {
    const uint64_t what = pick(20);
    if (what >= 10 && files_.empty()) return keep(fs_.create(name()));
    switch (what) {
      case 0: case 1: return keep(fs_.create(name()));
      case 2: return keep(fs_.create_or_replace(name()));
      case 3: return keep(fs_.open_read(name()));
      case 4: return note(fs_.rename(name(), name()));
      case 5: return note(fs_.remove(name()));
      case 6: return note(fs_.sync_folder(folder()));
      case 7: return note(fs_.create_folder("db/sub"));
      case 8: return look();
      case 9: return lock();
      default: break;
    }
    File& file = *files_[pick(files_.size())];
    if (what < 16) return note(file.write_at(pick(5) * 1500, block(static_cast<uint8_t>(pick(256)), pick(9000))));
    if (what < 18) return note(file.sync(SyncKind::kData));
    for (int i = 0; i < 4; ++i) {  // several reads: the old content can come back late
      Bytes out(100);
      note(file.read_at(pick(9000), out).status());
      answers += std::to_string(out[0]);
    }
  }
  void look() {
    const auto names = fs_.list(folder());
    note(names.status());
    if (names.ok()) answers += std::to_string(names.value().size());
    const auto space = fs_.free_space("db");
    note(space.status());
    if (space.ok()) answers += std::to_string(space.value());
  }
  void lock() {
    lock_.reset();
    auto result = fs_.lock("db", "me");
    note(result.status());
    if (result.ok()) lock_ = std::move(result).value();
  }

  SimFs& fs_;
  std::mt19937_64 random_;
  std::vector<std::unique_ptr<File>> files_;
  std::unique_ptr<FolderLock> lock_;
};

std::map<std::string, Bytes> everything(SimFs& fs) {
  std::map<std::string, Bytes> out;
  for (const std::string folder : {"db", "db/sub"}) {
    const auto names = fs.list(folder);
    if (!names.ok()) continue;
    for (const std::string& name : names.value()) out[join_path(folder, name)] = fs.content(join_path(folder, name)).value_or(Bytes{});
  }
  return out;
}

}  // namespace

TEST_CASE("one seed gives one run, with every kind of call and fault") {
  const auto run = [](uint64_t seed) {
    SimFs fs(seed);
    REQUIRE_OK(fs.create_folder("db"));
    Program program(fs, seed);
    for (int life = 0; life < 4; ++life) {
      program.set_faults();
      program.work(60);
      program.restart();
      if (!fs.list("db").ok()) REQUIRE_OK(fs.create_folder("db"));
    }
    return std::tuple(fs.trace(), program.answers, everything(fs), fs.operations(), fs.reads());
  };
  for (uint64_t seed = seed_or(1); seed < seed_or(1) + 40; ++seed) {
    CAPTURE(seed);
    const auto first = run(seed);
    CHECK(first == run(seed));
    CHECK(std::get<1>(first) != std::get<1>(run(seed + 1)));
  }
}

TEST_CASE("what is safe stays safe, whatever happens to other files, and every rare case occurs") {
  hooks::reset_probes();
  const std::map<std::string, Bytes> safe = {{"db/safe1", block(1, 100)}, {"db/safe2", block(2, 3 * kBlockSize)}, {"db/safe3", {}}};
  for (uint64_t seed = seed_or(1); seed < seed_or(1) + 150; ++seed) {
    CAPTURE(seed);
    SimFs fs(seed);
    REQUIRE_OK(fs.create_folder("db"));
    REQUIRE_OK(fs.sync_folder("."));
    for (const auto& [name, content] : safe) REQUIRE_OK(new_file(fs, name, content)->sync(SyncKind::kFull));
    REQUIRE_OK(fs.sync_folder("db"));
    Program program(fs, seed);
    for (int life = 0; life < 5; ++life) {
      program.set_faults();
      program.work(80);
      program.restart();
      for (const auto& [name, content] : safe) REQUIRE(fs.content(name) == content);
    }
    // After a power cut everything that is left is safe: a second one changes nothing.
    fs.power_cut();
    const auto left = everything(fs);
    fs.power_cut();
    REQUIRE(everything(fs) == left);
  }
#if defined(VW_TEST_HOOKS)
  for (const std::string probe :
       {"fs.sim_full_disk_refused_a_name", "fs.sim_full_disk_refused_old_bytes", "fs.sim_garbage", "fs.sim_garbage_in_a_4096_block",
        "fs.sim_bytes_of_a_removed_file", "fs.sim_torn_block", "fs.sim_old_content_at_once", "fs.sim_old_content_later", "fs.sim_failed_folder_sync_lost_a_name",
        "fs.sim_later_name_without_an_earlier", "fs.sim_two_names_of_one_file", "fs.sim_lost_folder_took_a_name_along",
        "fs.sim_space_came_back_late"}) {
    CAPTURE(probe);
    CHECK(hooks::probe_count(probe) > 0);
  }
#endif
}
