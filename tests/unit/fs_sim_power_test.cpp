// The simulated disk after a power cut or a crash in the middle of a call: blocks and names.
#include <algorithm>

#include "fs_test_disk.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr size_t kSector = 512;

// The value of all bytes in one sector of 512 bytes, or -1 if they differ.
int value_of_sector(const Bytes& content, size_t sector) {
  for (size_t i = sector * kSector; i < (sector + 1) * kSector; ++i) {
    if (content.at(i) != content.at(sector * kSector)) return -1;
  }
  return content.at(sector * kSector);
}

}  // namespace

TEST_CASE("for some seeds an unsynced write damages the safe bytes of its 4096-byte block") {
  const auto seen = outcomes(3000, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1, kSector));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(file->write_at(kSector, block(2, kSector)));
    fs.power_cut();
    const Bytes after = *fs.content("db/a");
    REQUIRE(after.size() >= kSector);
    return value_of_sector(after, 0) == 1 ? "safe" : after[0] == 1 && after[1] == 1 ? "half damaged" : "damaged";
  });
  CHECK_SEEN(seen, 10, "safe", "half damaged", "damaged");
}

TEST_CASE("an unsynced block can show the bytes of a removed file") {
  const auto seen = outcomes(1000, [](SimFs& fs) {
    REQUIRE_OK(new_file(fs, "db/old", block(7, 2 * kBlockSize))->sync(SyncKind::kFull));
    REQUIRE_OK(fs.remove("db/old"));
    auto file = must(fs.create("db/new"));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(file->write_at(0, block(2, 2 * kBlockSize)));
    fs.power_cut();
    const Bytes after = *fs.content("db/new");
    return std::ranges::count(after, uint8_t{7}) >= 512 ? "old file" : "other";
  });
  CHECK_SEEN(seen, 30, "old file", "other");
}

TEST_CASE("for other seeds each sector of 512 bytes has its own fate") {
  const auto seen = outcomes(300, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(file->write_at(0, block(2)));
    fs.power_cut();
    const Bytes after = *fs.content("db/a");
    for (size_t s = 0; s < 6; ++s) {
      if (value_of_sector(after, s) == 2 && value_of_sector(after, s + 1) == 1 && value_of_sector(after, s + 2) == 2) return "mixed";
    }
    return "other";
  });
  CHECK_SEEN(seen, 30, "mixed", "other");
}

TEST_CASE("names arrive in any order, also a later one without an earlier one") {
  std::set<std::string> kinds;
  outcomes(300, [&](SimFs& fs) {
    for (const char* name : {"db/1", "db/2", "db/3"}) new_file(fs, name);
    fs.power_cut();
    std::string there;
    for (const std::string& name : must(fs.list("db"))) there += name;
    kinds.insert(there);
    return "";
  });
  CHECK(kinds == std::set<std::string>{"", "1", "2", "3", "12", "13", "23", "123"});
}

TEST_CASE("after a crash in a rename, both names can exist, and then they are one file") {
  for (const bool crash_inside : {true, false}) {
    CAPTURE(crash_inside);
    const auto seen = outcomes(400, [&](SimFs& fs) {
      REQUIRE_OK(new_file(fs, "db/MANIFEST", block(1))->sync(SyncKind::kFull));
      REQUIRE_OK(new_file(fs, "db/MANIFEST.tmp", block(2))->sync(SyncKind::kFull));
      REQUIRE_OK(fs.sync_folder("db"));
      if (crash_inside) fs.crash_at(fs.operations() + 1);
      CHECK(fs.rename("db/MANIFEST.tmp", "db/MANIFEST").ok() != crash_inside);
      fs.power_cut();
      const auto to = fs.content("db/MANIFEST");
      const auto from = fs.content("db/MANIFEST.tmp");
      REQUIRE(to.has_value());
      REQUIRE((to == block(1) || to == block(2)));  // the target is never missing or mixed
      if (!from.has_value()) return to == block(1) ? "old, and the source is gone" : "new";
      CHECK(from == block(2));
      if (to == block(1)) return "old";
      // One file with two names: it takes its space once, a rename does nothing, and a
      // replacement of one name leaves the other one alone.
      fs.set_capacity(10 * kBlockSize);
      CHECK(must(fs.free_space("db")) == 9 * kBlockSize);
      REQUIRE_OK(fs.rename("db/MANIFEST.tmp", "db/MANIFEST"));
      CHECK(must(fs.list("db")) == std::vector<std::string>{"MANIFEST", "MANIFEST.tmp"});
      REQUIRE_OK(must(fs.create_or_replace("db/MANIFEST.tmp"))->write_at(0, block(3)));
      CHECK(fs.content("db/MANIFEST") == block(2));
      return "both names";
    });
    CHECK_SEEN(seen, 15, "old", "new", "both names", "old, and the source is gone");
  }
}

TEST_CASE("a folder sync makes the names in this folder safe, and no others") {
  const auto seen = outcomes(200, [](SimFs& fs) {
    REQUIRE_OK(fs.create_folder("other"));
    REQUIRE_OK(fs.sync_folder("."));
    new_file(fs, "db/a");
    new_file(fs, "other/b");
    REQUIRE_OK(fs.sync_folder("db"));
    fs.power_cut();
    CHECK(fs.content("db/a").has_value());
    return fs.content("other/b").has_value() ? "kept" : "lost";
  });
  CHECK_SEEN(seen, 40, "kept", "lost");
}

TEST_CASE("a folder needs a parent, and a lost folder takes everything below it along") {
  const auto seen = outcomes(200, [](SimFs& fs) {
    CHECK_CODE(fs.create_folder("no/such/parent"), Code::kNotFound);
    CHECK_CODE(fs.create("no/file").status(), Code::kNotFound);
    CHECK_CODE(fs.sync_folder("no"), Code::kNotFound);
    CHECK_CODE(fs.free_space("no").status(), Code::kNotFound);
    CHECK_CODE(fs.list("no").status(), Code::kNotFound);
    REQUIRE_OK(fs.create_folder("top"));
    REQUIRE_OK(fs.create_folder("top/inner"));
    REQUIRE_OK(new_file(fs, "top/inner/a", block(1))->sync(SyncKind::kFull));
    REQUIRE_OK(fs.sync_folder("top/inner"));
    REQUIRE_OK(fs.sync_folder("top"));
    fs.power_cut();
    if (fs.list("top").ok()) {
      CHECK(fs.content("top/inner/a") == block(1));
      return "kept";
    }
    CHECK_CODE(fs.list("top/inner").status(), Code::kNotFound);
    CHECK_FALSE(fs.content("top/inner/a").has_value());
    CHECK(must(fs.list(".")) == std::vector<std::string>{"db"});
    return "lost";
  });
  CHECK_SEEN(seen, 40, "kept", "lost");
}

TEST_CASE("a write that the crash hits leaves none, a part or all of its bytes") {
  const auto seen = outcomes(300, [](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    fs.crash_at(fs.operations() + 1);
    CHECK_CODE(file->write_at(0, block(1)), Code::kIoError);
    fs.process_kill();
    const Bytes content = *fs.content("db/a");
    CHECK(content == block(1, content.size()));
    return content.size() == kBlockSize ? "all" : content.empty() ? "none" : "a part";
  });
  CHECK(seen.at("a part") > 50);
  CHECK(seen.at("all") > 15);
}

TEST_CASE("a sync that the crash hits promises nothing") {
  const auto content = outcomes(300, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(file->write_at(0, block(2)));
    fs.crash_at(fs.operations() + 1);
    CHECK_CODE(file->sync(SyncKind::kData), Code::kIoError);
    fs.power_cut();
    const Bytes after = *fs.content("db/a");
    return after == block(1) ? "old" : after == block(2) ? "new" : "damaged";
  });
  CHECK_SEEN(content, 30, "old", "new", "damaged");
  const auto names = outcomes(300, [](SimFs& fs) {
    new_file(fs, "db/1");
    new_file(fs, "db/2");
    fs.crash_at(fs.operations() + 1);
    CHECK_CODE(fs.sync_folder("db"), Code::kIoError);
    fs.power_cut();
    const size_t left = must(fs.list("db")).size();
    return left == 0 ? "none" : left == 1 ? "one" : "both";
  });
  CHECK_SEEN(names, 40, "none", "one", "both");
}

TEST_CASE("a change of a name that the crash hits happened or not") {
  const std::map<std::string, std::function<Status(SimFs&)>> calls = {
      {"create", [](SimFs& fs) { return fs.create("db/new").status(); }},
      {"rename", [](SimFs& fs) { return fs.rename("db/a", "db/new"); }},
      {"remove", [](SimFs& fs) { return fs.remove("db/a"); }},
      {"create_folder", [](SimFs& fs) { return fs.create_folder("db/new"); }},
      {"lock", [](SimFs& fs) { return fs.lock("db", "me").status(); }},
  };
  for (const auto& [name, call] : calls) {
    CAPTURE(name);
    const auto seen = outcomes(200, [&](SimFs& fs) {
      new_file(fs, "db/a", block(1));
      fs.crash_at(fs.operations() + 1);
      CHECK_CODE(call(fs), Code::kIoError);
      CHECK(fs.stopped());
      fs.process_kill();
      return must(fs.list("db")) == std::vector<std::string>{"a"} ? "did not happen" : "happened";
    });
    CHECK_SEEN(seen, 50, "did not happen", "happened");
  }
  const auto replaced = outcomes(200, [](SimFs& fs) {
    new_file(fs, "db/a", block(1));
    fs.crash_at(fs.operations() + 1);
    CHECK_CODE(fs.create_or_replace("db/a").status(), Code::kIoError);
    fs.process_kill();
    const auto content = fs.content("db/a");
    return !content.has_value() ? "gone" : content->empty() ? "new" : "old";
  });
  CHECK_SEEN(replaced, 30, "old", "gone", "new");
}

TEST_CASE("a file that was opened before a power cut or a kill fails in every call") {
  for (const bool power : {true, false}) {
    CAPTURE(power);
    outcomes(20, [&](SimFs& fs) {
      auto writer = new_file(fs, "db/a", block(1));
      REQUIRE_OK(writer->sync(SyncKind::kFull));
      REQUIRE_OK(fs.sync_folder("db"));
      auto reader = must(fs.open_read("db/a"));
      power ? fs.power_cut() : fs.process_kill();
      const uint64_t operations = fs.operations();
      for (File* file : {writer.get(), reader.get()}) {
        Bytes out(1);
        CHECK_CODE(file->read_at(0, out).status(), Code::kIoError);
        CHECK_CODE(file->write_at(0, block(2)), Code::kIoError);
        CHECK_CODE(file->sync(SyncKind::kFull), Code::kIoError);
        CHECK_CODE(file->size().status(), Code::kIoError);
      }
      CHECK(fs.operations() == operations);
      CHECK(fs.content("db/a") == block(1));
      return "";
    });
  }
}
