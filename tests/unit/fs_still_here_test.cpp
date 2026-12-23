// The question whether the path of a lock still leads to the locked file.
#include <filesystem>

#include "fs_test_disk.h"

using namespace vw;
using namespace vw::test;

namespace {

void check_answers(Fs& fs, const std::string& folder) {
  auto lock = must(fs.lock(folder, "me"));
  REQUIRE_OK(lock->still_here());
  static_cast<void>(new_file(fs, join_path(folder, "MANIFEST"), Bytes(10)));
  REQUIRE_OK(lock->still_here());
  REQUIRE_OK(fs.remove(join_path(folder, "LOCK")));
  CHECK_CODE(lock->still_here(), Code::kIoError);
  static_cast<void>(new_file(fs, join_path(folder, "LOCK")));  // the same name, but another file
  const Status other = lock->still_here();
  CHECK_CODE(other, Code::kIoError);
  CHECK(other.message().find(folder) != std::string::npos);
}

}  // namespace

TEST_CASE("a lock knows that another LOCK file is at its path, on both disks") {
  SimFs simulated(1);
  REQUIRE_OK(simulated.create_folder("db"));
  check_answers(simulated, "db");
  const TempFolder temp;
  check_answers(real_env().fs, temp.path());
}

TEST_CASE("a lock of the simulated disk does not answer for a new life of the machine") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  REQUIRE_OK(fs.sync_folder("."));
  const auto lock = must(fs.lock("db", "me"));
  REQUIRE_OK(fs.sync_folder("db"));
  fs.process_kill();
  CHECK_CODE(lock->still_here(), Code::kIoError);
}

TEST_CASE("real disk: a folder that was moved, exchanged, or moved back") {
  const TempFolder temp;
  Fs& fs = real_env().fs;
  const std::string here = temp.path() + "/db";
  const std::string old = temp.path() + "/old";
  const std::string copy = temp.path() + "/copy";
  REQUIRE_OK(fs.create_folder(here));
  REQUIRE_OK(fs.create_folder(copy));
  static_cast<void>(must(fs.lock(copy, "an owner that is gone")));
  const auto lock = must(fs.lock(here, "me"));
  std::filesystem::rename(here, old);
  CHECK(lock->still_here().message().find(here + " was moved or deleted") != std::string::npos);
  std::filesystem::rename(copy, here);
  CHECK(lock->still_here().message().find("another folder is now at " + here) != std::string::npos);
  std::filesystem::rename(here, copy);
  std::filesystem::rename(old, here);
  REQUIRE_OK(lock->still_here());
}
