// The simulated disk must be at least as harsh as a real one. These tests check the disk itself.
#include <set>

#include "fs/sim_fs.h"
#include "test_util.h"

using namespace vw;
using vw::test::bytes_of;
using vw::test::must;

namespace {

Bytes block(uint8_t value, size_t size = kBlockSize) { return Bytes(size, value); }

// Runs `body` on a fresh disk for many seeds.
template <class Body>
void for_seeds(uint64_t count, Body body) {
  for (uint64_t seed = 1; seed <= count; ++seed) {
    CAPTURE(seed);
    SimFs fs(seed);
    REQUIRE_OK(fs.create_folder("db"));
    REQUIRE_OK(fs.sync_folder("."));
    body(fs);
  }
}

}  // namespace

TEST_CASE("synced content under a synced name survives every power cut") {
  for_seeds(200, [](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    REQUIRE_OK(file->write_at(0, block(7)));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(fs.sync_folder("db"));
    fs.power_cut();
    CHECK(fs.content("db/a") == block(7));
  });
}

TEST_CASE("a file whose folder was not synced can vanish, although the file was synced") {
  int lost = 0;
  for_seeds(200, [&](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    REQUIRE_OK(file->write_at(0, block(7)));
    REQUIRE_OK(file->sync(SyncKind::kFull));
    fs.power_cut();
    if (!fs.content("db/a").has_value()) ++lost;
  });
  CHECK(lost > 20);
  CHECK(lost < 180);
}

TEST_CASE("a new folder that was not synced into its parent can vanish with its files") {
  int lost = 0;
  for (uint64_t seed = 1; seed <= 100; ++seed) {
    SimFs fs(seed);
    REQUIRE_OK(fs.create_folder("db"));
    auto file = must(fs.create("db/a"));
    REQUIRE_OK(file->sync(SyncKind::kFull));
    REQUIRE_OK(fs.sync_folder("db"));
    fs.power_cut();
    if (!fs.content("db/a").has_value()) ++lost;
  }
  CHECK(lost > 20);
}

TEST_CASE("unsynced content becomes old, new, short, torn and garbage over many seeds") {
  std::set<std::string> kinds;
  for_seeds(600, [&](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    REQUIRE_OK(file->write_at(0, block(1, 2048)));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(file->write_at(0, block(2, 4096)));
    fs.power_cut();
    const Bytes after = *fs.content("db/a");
    if (after == block(1, 2048)) kinds.insert("old");
    if (after == block(2, 4096)) kinds.insert("new");
    if (after.size() < 4096) kinds.insert("short");
    for (size_t s = 0; s + 512 <= after.size(); s += 512) {
      const std::set<uint8_t> values(after.begin() + static_cast<std::ptrdiff_t>(s),
                                     after.begin() + static_cast<std::ptrdiff_t>(s + 512));
      if (values.size() > 3) kinds.insert("garbage");
      if (values == std::set<uint8_t>{1, 2}) kinds.insert("torn");
    }
  });
  CHECK(kinds == std::set<std::string>{"garbage", "new", "old", "short", "torn"});
}

TEST_CASE("a write never damages a neighbouring sector that was already safe") {
  for_seeds(300, [](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    REQUIRE_OK(file->write_at(0, block(1)));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(file->write_at(kBlockSize, block(2)));
    fs.power_cut();
    const Bytes after = *fs.content("db/a");
    REQUIRE(after.size() >= kBlockSize);
    CHECK(Bytes(after.begin(), after.begin() + kBlockSize) == block(1));
  });
}

TEST_CASE("a killed process loses nothing that was written") {
  for_seeds(50, [](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    REQUIRE_OK(file->write_at(0, block(3)));
    fs.process_kill();
    CHECK(fs.content("db/a") == block(3));
    CHECK_CODE(file->write_at(0, block(4)), Code::kIoError);  // the old handle is dead
  });
}

TEST_CASE("after a failed sync, the next sync says ok although data can be gone") {
  int lost = 0;
  int cache_differs = 0;
  for_seeds(200, [&](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(file->write_at(0, block(5)));
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(file->sync(SyncKind::kData), Code::kIoError);
    CHECK(file->sync(SyncKind::kData).ok());  // the lie that real systems tell
    const Bytes seen = *fs.content("db/a");
    fs.power_cut();
    if (fs.content("db/a") != block(5)) ++lost;
    if (fs.content("db/a") != seen) ++cache_differs;
  });
  CHECK(lost > 40);
  CHECK(cache_differs > 10);
}

TEST_CASE("a rename is atomic, and it can be undone by a power cut before the folder sync") {
  int old_seen = 0;
  int new_seen = 0;
  for_seeds(300, [&](SimFs& fs) {
    auto first = must(fs.create("db/MANIFEST"));
    REQUIRE_OK(first->write_at(0, block(1)));
    REQUIRE_OK(first->sync(SyncKind::kFull));
    REQUIRE_OK(fs.sync_folder("db"));
    auto second = must(fs.create_or_replace("db/MANIFEST.tmp"));
    REQUIRE_OK(second->write_at(0, block(2)));
    REQUIRE_OK(second->sync(SyncKind::kFull));
    REQUIRE_OK(fs.rename("db/MANIFEST.tmp", "db/MANIFEST"));
    fs.power_cut();
    const auto after = fs.content("db/MANIFEST");
    REQUIRE(after.has_value());
    REQUIRE((*after == block(1) || *after == block(2)));
    ++(*after == block(1) ? old_seen : new_seen);
  });
  CHECK(old_seen > 30);
  CHECK(new_seen > 30);
}

TEST_CASE("a removed file can come back before the folder sync, but not after it") {
  int back = 0;
  for_seeds(200, [&](SimFs& fs) {
    static_cast<void>(must(fs.create("db/a")));
    static_cast<void>(must(fs.create("db/b")));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(fs.remove("db/a"));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(fs.remove("db/b"));
    fs.power_cut();
    CHECK_FALSE(fs.content("db/a").has_value());
    if (fs.content("db/b").has_value()) ++back;
  });
  CHECK(back > 40);
}

TEST_CASE("the disk stops at the chosen operation and stays stopped") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  fs.crash_at(fs.operations() + 2);
  auto file = must(fs.create("db/a"));
  CHECK_CODE(file->write_at(0, block(1)), Code::kIoError);
  CHECK(fs.stopped());
  CHECK_CODE(fs.create("db/b").status(), Code::kIoError);
  CHECK_CODE(fs.list("db").status(), Code::kIoError);
  fs.power_cut();
  CHECK_FALSE(fs.stopped());
}

TEST_CASE("a full disk refuses growth but still allows a file to be removed") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  fs.set_capacity(3 * kBlockSize);
  auto file = must(fs.create("db/a"));
  REQUIRE_OK(file->write_at(0, block(1, 2 * kBlockSize)));
  CHECK(must(fs.free_space("db")) == kBlockSize);
  CHECK_CODE(file->write_at(2 * kBlockSize, block(2, 2 * kBlockSize)), Code::kResourceExhausted);
  CHECK(must(file->size()) == 2 * kBlockSize);
  REQUIRE_OK(file->write_at(0, block(3)));
  REQUIRE_OK(fs.remove("db/a"));
  CHECK(must(fs.free_space("db")) == 3 * kBlockSize);
}

TEST_CASE("one seed gives one run") {
  const auto run = [](uint64_t seed) {
    SimFs fs(seed);
    static_cast<void>(fs.create_folder("db"));
    auto file = must(fs.create("db/a"));
    for (int i = 0; i < 20; ++i) static_cast<void>(file->write_at(static_cast<uint64_t>(i) * 700, block(9, 900)));
    fs.power_cut();
    return fs.content("db/a");
  };
  int different = 0;
  for (uint64_t seed = 1; seed < 30; ++seed) {
    CHECK(run(seed) == run(seed));
    if (run(seed) != run(seed + 1)) ++different;
  }
  CHECK(different > 10);
}

TEST_CASE("only one owner can hold the folder, and a crash frees it") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  auto lock = must(fs.lock("db", "me"));
  CHECK_CODE(fs.lock("db", "you").status(), Code::kLocked);
  fs.process_kill();
  auto after_crash = must(fs.lock("db", "you"));
  lock.reset();  // the lock of the dead process must not free the new one
  CHECK_CODE(fs.lock("db", "third").status(), Code::kLocked);
}
