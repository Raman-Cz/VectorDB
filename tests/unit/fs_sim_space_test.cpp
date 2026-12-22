// A full simulated disk: what it refuses, how often, and when space comes back.
#include "fs_test_disk.h"

using namespace vw;
using namespace vw::test;

namespace {

// Fills the disk: no block is free after this call.
void fill_up(SimFs& fs) {
  fs.set_capacity(1 << 30);
  fs.set_capacity((1 << 30) - must(fs.free_space("db")));
  REQUIRE(must(fs.free_space("db")) == 0);
}

std::string word_for(const Status& status) {
  if (status.ok()) return "allowed";
  CHECK_CODE(status, Code::kResourceExhausted);
  return "refused";
}

}  // namespace

TEST_CASE("a full disk refuses every change of a name often, but not always, and then changes nothing") {
  const std::map<std::string, std::function<Status(SimFs&)>> calls = {
      {"create", [](SimFs& fs) { return fs.create("db/new").status(); }},
      {"create_or_replace", [](SimFs& fs) { return fs.create_or_replace("db/new").status(); }},
      {"rename", [](SimFs& fs) { return fs.rename("db/a", "db/new"); }},
      {"remove", [](SimFs& fs) { return fs.remove("db/a"); }},
      {"create_folder", [](SimFs& fs) { return fs.create_folder("db/new"); }},
  };
  for (const auto& [name, call] : calls) {
    CAPTURE(name);
    const auto seen = outcomes(200, [&](SimFs& fs) {
      new_file(fs, "db/a", block(1));
      fill_up(fs);
      const std::string word = word_for(call(fs));
      if (word == "refused") CHECK(must(fs.list("db")) == std::vector<std::string>{"a"});
      return word;
    });
    CHECK_SEEN(seen, 60, "allowed", "refused");
  }
}

TEST_CASE("a full disk that refuses create_or_replace can have lost the old file") {
  const auto seen = outcomes(200, [&](SimFs& fs) {
    new_file(fs, "db/a", block(1));
    fill_up(fs);
    if (fs.create_or_replace("db/a").ok()) return "allowed";
    return fs.content("db/a").has_value() ? "refused, old file there" : "refused, old file gone";
  });
  CHECK_SEEN(seen, 30, "allowed", "refused, old file there", "refused, old file gone");
}

TEST_CASE("a full disk often refuses to write over bytes that are there already") {
  const auto seen = outcomes(200, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1));
    fill_up(fs);
    return word_for(file->write_at(100, block(2, 50)));
  });
  CHECK_SEEN(seen, 60, "allowed", "refused");
}

TEST_CASE("a full disk always refuses a new block, at the end and in a hole") {
  outcomes(100, [](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    REQUIRE_OK(file->write_at(3 * kBlockSize, block(1)));  // three blocks are a hole
    fs.set_capacity(2 * kBlockSize);
    CHECK(must(fs.free_space("db")) == kBlockSize);  // a hole takes no space
    REQUIRE_OK(file->write_at(kBlockSize, block(2, 10)));
    CHECK(must(fs.free_space("db")) == 0);
    CHECK_CODE(file->write_at(0, block(3)), Code::kResourceExhausted);
    CHECK_CODE(file->write_at(4 * kBlockSize, block(3, 1)), Code::kResourceExhausted);
    const Bytes content = *fs.content("db/a");
    CHECK(content.size() == 4 * kBlockSize);
    CHECK(Bytes(content.begin(), content.begin() + kBlockSize) == block(0));
    return "";
  });
}

TEST_CASE("a refused write leaves none, some or all of the bytes that still fit") {
  const auto seen = outcomes(300, [](SimFs& fs) {
    fs.set_capacity(2 * kBlockSize);
    auto file = must(fs.create("db/a"));
    CHECK_CODE(file->write_at(0, block(1, 3 * kBlockSize)), Code::kResourceExhausted);
    const Bytes content = *fs.content("db/a");
    REQUIRE(content.size() <= 2 * kBlockSize);
    CHECK(content == block(1, content.size()));
    return content.size() == 2 * kBlockSize ? "all" : content.empty() ? "none" : "some";
  });
  CHECK(seen.at("some") > 50);
  CHECK(seen.at("all") > 50);
}

TEST_CASE("the space of a removed or replaced file comes back after the folder sync, and sometimes later") {
  const std::map<std::string, std::function<Status(SimFs&)>> calls = {
      {"remove", [](SimFs& fs) { return fs.remove("db/a"); }},
      {"rename over it", [](SimFs& fs) { return fs.rename("db/small", "db/a"); }},
      {"create_or_replace", [](SimFs& fs) { return fs.create_or_replace("db/a").status(); }},
  };
  for (const auto& [name, call] : calls) {
    CAPTURE(name);
    const auto seen = outcomes(200, [&](SimFs& fs) {
      new_file(fs, "db/a", block(1, 5 * kBlockSize));
      new_file(fs, "db/small");
      REQUIRE_OK(fs.create_folder("db/sub"));
      fs.set_capacity(6 * kBlockSize);
      REQUIRE_OK(call(fs));
      CHECK(must(fs.free_space("db")) == kBlockSize);
      REQUIRE_OK(fs.sync_folder("db/sub"));
      fs.fail_sync_at(fs.operations() + 1);
      CHECK_CODE(fs.sync_folder("db"), Code::kIoError);
      CHECK(must(fs.free_space("db")) == kBlockSize);  // neither another folder nor a failed sync
      REQUIRE_OK(fs.sync_folder("db"));
      if (must(fs.free_space("db")) == 6 * kBlockSize) return "at once";
      for (int i = 0; i < 20; ++i) static_cast<void>(must(fs.free_space("db")));
      CHECK(must(fs.free_space("db")) == 6 * kBlockSize);
      return "later";
    });
    CHECK_SEEN(seen, 60, "at once", "later");
  }
}

TEST_CASE("space is free again after a power cut, if the file is really gone") {
  const auto seen = outcomes(200, [](SimFs& fs) {
    REQUIRE_OK(new_file(fs, "db/a", block(1))->sync(SyncKind::kFull));
    REQUIRE_OK(fs.sync_folder("db"));
    fs.set_capacity(10 * kBlockSize);
    REQUIRE_OK(fs.remove("db/a"));
    fs.power_cut();
    const bool back = fs.content("db/a").has_value();
    CHECK(must(fs.free_space("db")) == (back ? 9 : 10) * kBlockSize);
    return back ? "came back" : "gone";
  });
  CHECK_SEEN(seen, 40, "came back", "gone");
}
