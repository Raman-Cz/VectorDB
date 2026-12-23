// The new folder of a backup or a salvage: what it takes, and what it deletes after an error.
#include "engine/target_folder.h"

#include <algorithm>
#include <filesystem>

#include "engine_test_machine.h"
#include "engine_test_other_fs.h"

using namespace vw;
using namespace vw::test;

namespace {

using Names = std::vector<std::string>;

constexpr uint64_t kSeeds = 20;  // the simulated disk decides by the seed what survives a power cut
const Status kFault = {Code::kIoError, "a fault"};

void write_safe(Fs& fs, const std::string& path) {
  const auto file = must(fs.create(path));
  REQUIRE_OK(file->write_at(0, bytes_of("content of " + path)));
  REQUIRE_OK(file->sync(SyncKind::kFull));
}

bool says(const Status& status, const std::string& text) { return status.message().find(text) != std::string::npos; }

}  // namespace

TEST_CASE("after an error, only the files of a database are deleted") {
  SimFs disk(1);
  TargetFolder target = must(TargetFolder::claim(disk, "db", "new"));
  for (const std::string name : {"MANIFEST", "MANIFEST.tmp", "00000001.wal", "00000004.seg", "00000005.graph", "notes.txt", "photo.seg"}) {
    write_safe(disk, "new/" + name);
  }
  const Status status = target.give_up(kFault);
  CHECK_CODE(status, Code::kIoError);
  CHECK(status.message().starts_with("a fault. "));
  Names left = must(disk.list("new"));
  std::ranges::sort(left);
  CHECK(left == Names{"notes.txt", "photo.seg"});
}

TEST_CASE("after an error, a new folder goes away, and a folder of the user stays") {
  SimFs disk(1);
  REQUIRE_OK(disk.create_folder("mine"));
  for (const std::string name : {"new", "mine"}) {
    CAPTURE(name);
    TargetFolder target = must(TargetFolder::claim(disk, "db", name));
    write_safe(disk, name + "/00000004.seg");
    CHECK(says(target.give_up(kFault), "The new files were deleted"));
  }
  CHECK_CODE(disk.list("new").status(), Code::kNotFound);
  CHECK(must(disk.list("mine")).empty());
}

TEST_CASE("after an error, the files stay if somebody has opened the new database") {
  SimFs disk(1);
  TargetFolder target = must(TargetFolder::claim(disk, "db", "new"));
  write_safe(disk, "new/MANIFEST");
  write_safe(disk, "new/00000004.seg");
  target.release_lock();
  const auto owner = must(disk.lock("new", "another program"));
  CHECK(says(target.give_up(kFault), "Files are left in new"));
  CHECK(disk.content("new/MANIFEST").has_value());
  CHECK(disk.content("new/00000004.seg").has_value());
}

TEST_CASE("a power cut after an error never brings the manifest back") {
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    CAPTURE(seed);
    SimFs disk(seed);
    TargetFolder target = must(TargetFolder::claim(disk, "db", "new"));
    write_safe(disk, "new/00000004.seg");
    write_safe(disk, "new/MANIFEST");
    REQUIRE_OK(disk.sync_folder("new"));
    CHECK(says(target.give_up(kFault), "The new files were deleted"));
    disk.power_cut();
    CHECK_FALSE(disk.content("new/MANIFEST").has_value());
  }
}

TEST_CASE("a power cut never takes the new folder away when its files are safe") {
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    CAPTURE(seed);
    SimFs disk(seed);
    const TargetFolder target = must(TargetFolder::claim(disk, "db", "new"));
    write_safe(disk, "new/MANIFEST");
    REQUIRE_OK(disk.sync_folder("new"));
    disk.power_cut();
    CHECK(disk.content("new/MANIFEST").has_value());
  }
}

TEST_CASE("a folder that somebody fills just before the lock is refused, and it stays as it is") {
  SimFs disk(1);
  LockWatchFs fs(disk, [&] {
    write_safe(disk, "new/MANIFEST");
    return Status();
  });
  CHECK_CODE(TargetFolder::claim(fs, "db", "new").status(), Code::kAlreadyExists);
  CHECK(*disk.content("new/MANIFEST") == bytes_of("content of new/MANIFEST"));
}

TEST_CASE("if somebody else has the lock, no new empty folder stays") {
  SimFs disk(1);
  REQUIRE_OK(disk.create_folder("mine"));
  LockWatchFs fs(disk, [] { return Status(Code::kLocked, "taken"); });
  CHECK_CODE(TargetFolder::claim(fs, "db", "new").status(), Code::kLocked);
  CHECK_CODE(disk.list("new").status(), Code::kNotFound);
  CHECK_CODE(TargetFolder::claim(fs, "db", "mine").status(), Code::kLocked);
  REQUIRE_OK(disk.list("mine").status());
}

TEST_CASE("a link into the database folder is no way around the rule, on the real disk") {
  const TempFolder folder;
  const std::string source = join_path(folder.path(), "db");
  const std::string link = join_path(folder.path(), "link");
  auto db = must(Database::open(real_env(), source, manual_options()));
  must(db->create_collection(docs_spec()));
  std::filesystem::create_directory_symlink(source, link);
  CHECK_CODE(db->backup(link + "/copy"), Code::kInvalidArgument);
  CHECK_CODE(db->backup(link), Code::kInvalidArgument);
  REQUIRE_OK(db->close());
  db.reset();
  CHECK_CODE(salvage(real_env(), source, link + "/copy").status(), Code::kInvalidArgument);
  CHECK_CODE(salvage(real_env(), link, source + "/copy").status(), Code::kInvalidArgument);
  CHECK_FALSE(std::filesystem::exists(source + "/copy"));
}
