// A lock with an empty note: it keeps owners away and changes nothing on the disk. Salvage takes it
// on a folder that must not change.
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>

#include "fs/sim_fs.h"
#include "test_util.h"

using namespace vw;
using namespace vw::test;

namespace {

// 0: the child got the lock. 1: another owner has it. 2: another error. -1: it had no answer in time.
int child_takes_lock(Fs& fs, const std::string& folder, const std::string& note) {
  const pid_t child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    ::alarm(10);
    const auto result = fs.lock(folder, note);
    ::_exit(result.ok() ? 0 : result.status().code() == Code::kLocked ? 1 : 2);
  }
  int state = 0;
  REQUIRE(::waitpid(child, &state, 0) == child);
  return WIFEXITED(state) ? WEXITSTATUS(state) : -1;
}

void check_rules(Fs& fs, const std::string& folder) {
  CHECK_CODE(fs.lock(folder, "").status(), Code::kNotFound);
  CHECK(must(fs.list(folder)).empty());
  auto owner = must(fs.lock(folder, "an owner"));
  CHECK_CODE(fs.lock(folder, "").status(), Code::kLocked);
  owner.reset();
  auto look = must(fs.lock(folder, ""));
  CHECK_CODE(fs.lock(folder, "").status(), Code::kLocked);
  CHECK_CODE(fs.lock(folder, "an owner").status(), Code::kLocked);
  look.reset();
  owner = must(fs.lock(folder, "an owner"));
}

}  // namespace

TEST_CASE("a lock that only looks, on the simulated disk") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  check_rules(fs, "db");
  const uint64_t operations = fs.operations();
  must(fs.lock("db", "")).reset();
  CHECK(fs.operations() == operations);
  CHECK(fs.content("db/LOCK") == bytes_of("an owner"));
}

TEST_CASE("a lock that only looks, on the real disk and between processes") {
  const TempFolder folder;
  Fs& fs = real_env().fs;
  check_rules(fs, folder.path());
  const std::string path = join_path(folder.path(), "LOCK");
  const auto changed = std::filesystem::last_write_time(path);
  REQUIRE(::chmod(path.c_str(), 0400) == 0);  // also a file that nobody can write
  {
    const auto look = must(fs.lock(folder.path(), ""));
    CHECK(child_takes_lock(fs, folder.path(), "") == 0);  // two that look do not disturb each other
    REQUIRE(::chmod(path.c_str(), 0600) == 0);
    CHECK(child_takes_lock(fs, folder.path(), "an owner") == 1);
  }
  CHECK(std::filesystem::last_write_time(path) == changed);
  std::ifstream file(path);
  std::string note;
  std::getline(file, note);
  CHECK(note == "an owner");
  const auto owner = must(fs.lock(folder.path(), "the parent"));
  CHECK(child_takes_lock(fs, folder.path(), "") == 1);
}

TEST_CASE("a LOCK that is no normal file is refused, and the call never waits for one") {
  const TempFolder folder;
  Fs& fs = real_env().fs;
  const std::string path = join_path(folder.path(), "LOCK");
  REQUIRE(::mkfifo(path.c_str(), 0600) == 0);
  CHECK(child_takes_lock(fs, folder.path(), "") == 2);
  CHECK(child_takes_lock(fs, folder.path(), "an owner") == 2);
  REQUIRE_OK(fs.remove(path));
  REQUIRE(::mkdir(path.c_str(), 0700) == 0);
  CHECK(child_takes_lock(fs, folder.path(), "") == 2);
  REQUIRE(::rmdir(path.c_str()) == 0);
  // Not even if the target of the link is a normal file.
  std::ofstream(join_path(folder.path(), "other")) << "content";
  REQUIRE(::symlink("other", path.c_str()) == 0);
  CHECK(child_takes_lock(fs, folder.path(), "") == 2);
  CHECK(child_takes_lock(fs, folder.path(), "an owner") == 2);
  std::ifstream other(join_path(folder.path(), "other"));
  std::string content;
  std::getline(other, content);
  CHECK(content == "content");
}
