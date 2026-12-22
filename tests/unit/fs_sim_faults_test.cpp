// Faults of the simulated disk without a power cut: failed calls, locks, and the clock.
#include "fs_test_disk.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("after a failed sync, reads show the new content, or the old one at once or later") {
  const auto seen = outcomes(400, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(file->write_at(0, block(2)));
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(file->sync(SyncKind::kData), Code::kIoError);
    CHECK(file->sync(SyncKind::kData).ok());  // the lie that real systems tell
    const auto shows_new = [&] {
      Bytes out(kBlockSize);
      CHECK(must(file->read_at(0, out)) == kBlockSize);
      return out == block(2);
    };
    if (!shows_new()) return "old at once";
    for (int i = 0; i < 10; ++i) {
      if (!shows_new()) return "old later";
    }
    fs.power_cut();
    return fs.content("db/a") == block(2) ? "all was safe" : "new until the power cut";
  });
  INFO(text(seen));
  for (const char* word : {"old at once", "old later", "new until the power cut"}) {
    CAPTURE(word);
    CHECK(seen.at(word) > 40);
  }
}

TEST_CASE("a write after a failed sync stays visible when the old content comes back") {
  const auto seen = outcomes(300, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1, 2 * kBlockSize));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(file->write_at(0, block(2)));
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(file->sync(SyncKind::kData), Code::kIoError);
    REQUIRE_OK(file->write_at(kBlockSize, block(3)));
    std::string word = "new";
    for (int i = 0; i < 10; ++i) {
      Bytes out(2 * kBlockSize);
      REQUIRE_OK(read_exact(*file, 0, out));
      CHECK(Bytes(out.begin() + kBlockSize, out.end()) == block(3));
      if (Bytes(out.begin(), out.begin() + kBlockSize) != block(2)) word = "old";
    }
    return word;
  });
  CHECK_SEEN(seen, 50, "new", "old");
}

TEST_CASE("lost bytes at the end of a file read as zeros while it is open, and are gone after a kill") {
  const auto open = outcomes(600, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(file->write_at(kBlockSize, block(2)));
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(file->sync(SyncKind::kData), Code::kIoError);
    const uint64_t size = must(file->size());
    std::string word = size == 2 * kBlockSize ? "the same length" : "shorter at once";
    for (int i = 0; i < 10; ++i) {
      Bytes out(kBlockSize);
      CHECK(must(file->read_at(kBlockSize, out)) == size - kBlockSize);  // the length stays as it is
      if (size == 2 * kBlockSize && out == block(0)) word = "zeros at the end";
    }
    return word;
  });
  CHECK_SEEN(open, 10, "the same length", "shorter at once", "zeros at the end");
  const auto killed = outcomes(600, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(file->write_at(kBlockSize, block(2)));
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(file->sync(SyncKind::kData), Code::kIoError);
    const uint64_t size = must(file->size());
    fs.process_kill();
    return fs.content("db/a")->size() < size ? "shorter after the kill" : "the same";
  });
  CHECK_SEEN(killed, 10, "shorter after the kill", "the same");
}

TEST_CASE("a failed sync can leave blocks that are old, new, torn or garbage") {
  std::set<std::string> kinds;
  outcomes(400, [&](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1, 5 * kBlockSize));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(fs.sync_folder("db"));
    REQUIRE_OK(file->write_at(0, block(2, 4 * kBlockSize)));
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(file->sync(SyncKind::kData), Code::kIoError);
    fs.power_cut();
    const Bytes after = *fs.content("db/a");
    REQUIRE(after.size() == 5 * kBlockSize);
    for (size_t at = 0; at < 4 * kBlockSize; at += 512) {
      const auto begin = after.begin() + static_cast<std::ptrdiff_t>(at);
      const std::set<uint8_t> values(begin, begin + 512);
      kinds.insert(values == std::set<uint8_t>{1} ? "old" : values == std::set<uint8_t>{2} ? "new" :
                   values == std::set<uint8_t>{1, 2} ? "torn" : "garbage");
    }
    CHECK(Bytes(after.begin() + 4 * kBlockSize, after.end()) == block(1));  // the untouched block is safe
    return "";
  });
  CHECK(kinds == std::set<std::string>{"garbage", "new", "old", "torn"});
}

TEST_CASE("a failed folder sync loses some changes, and the next one says ok") {
  const auto seen = outcomes(300, [](SimFs& fs) {
    REQUIRE_OK(fs.create_folder("db/sub"));
    for (const char* name : {"db/1", "db/2", "db/3"}) new_file(fs, name);
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(fs.sync_folder("db"), Code::kIoError);
    REQUIRE_OK(fs.sync_folder("db"));
    CHECK(must(fs.list("db")).size() == 4);  // nobody sees the loss before the power cut
    fs.power_cut();
    const size_t left = must(fs.list("db")).size();
    return left == 4 ? "all" : left == 0 ? "none" : "some";
  });
  CHECK_SEEN(seen, 8, "all", "some", "none");
  const auto folder = outcomes(200, [](SimFs& fs) {
    REQUIRE_OK(fs.create_folder("late"));
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(fs.sync_folder("."), Code::kIoError);
    REQUIRE_OK(fs.sync_folder("."));
    fs.power_cut();
    return fs.list("late").ok() ? "kept" : "lost";
  });
  CHECK_SEEN(folder, 50, "kept", "lost");
}

TEST_CASE("a new folder whose sync failed can be made safe only by creating it again") {
  uint32_t lost = 0;
  for (uint64_t seed = 1; seed <= 200; ++seed) {
    CAPTURE(seed);
    for (const bool again : {false, true}) {
      SimFs fs(seed);
      REQUIRE_OK(fs.create_folder("db"));
      fs.fail_sync_at(fs.operations() + 1);
      CHECK_CODE(fs.sync_folder("."), Code::kIoError);
      if (again) {
        REQUIRE_OK(fs.remove_folder("db"));
        REQUIRE_OK(fs.create_folder("db"));
      }
      REQUIRE_OK(fs.sync_folder("."));
      fs.power_cut();
      const bool exists = fs.list("db").ok();
      if (again) CHECK(exists);
      if (!again && !exists) ++lost;
    }
  }
  CHECK(lost > 20);
}

TEST_CASE("a failed write leaves none, a part or all of its bytes") {
  const auto seen = outcomes(300, [](SimFs& fs) {
    auto file = must(fs.create("db/a"));
    fs.fail_write_at(fs.operations() + 1);
    CHECK_CODE(file->write_at(0, block(1)), Code::kIoError);
    const Bytes content = *fs.content("db/a");
    CHECK(content == block(1, content.size()));
    return content.size() == kBlockSize ? "all" : content.empty() ? "none" : "a part";
  });
  CHECK(seen.at("a part") > 50);
  CHECK(seen.at("all") > 15);
}

TEST_CASE("several faults can wait at the same time") {
  const auto failed_operations = [](SimFs& fs) {
    std::vector<uint64_t> failed;
    auto file = must(fs.create("db/a"));  // operation 3, after the folder and its sync
    while (fs.operations() < 12 && !fs.stopped()) {
      if (!file->write_at(0, block(1)).ok()) failed.push_back(fs.operations());
    }
    return failed;
  };
  using Numbers = std::vector<uint64_t>;
  outcomes(3, [&](SimFs& fs) {
    fs.crash_at(20);
    fs.crash_at(11);
    fs.fail_sync_at(5);
    fs.fail_write_at(7);
    fs.fail_sync_at(8);
    CHECK(failed_operations(fs) == Numbers{5, 7, 8, 11});
    CHECK(fs.stopped());
    return "";
  });
  outcomes(3, [&](SimFs& fs) {
    fs.crash_at(6);
    fs.fail_sync_at(5);
    fs.fail_write_at(7);
    fs.crash_at(0);       // forgets the crashes only
    CHECK(failed_operations(fs) == Numbers{5, 7});
    return "";
  });
  outcomes(3, [&](SimFs& fs) {
    fs.fail_sync_at(5);
    fs.fail_write_at(0);  // one list for both names
    fs.fail_write_at(9);
    CHECK(failed_operations(fs) == Numbers{9});
    return "";
  });
  for (const bool power : {true, false}) {
    outcomes(3, [&](SimFs& fs) {
      fs.crash_at(5);
      fs.fail_sync_at(6);
      fs.fail_read_at(fs.reads() + 1);
      power ? fs.power_cut() : fs.process_kill();
      CHECK(failed_operations(fs).empty());
      CHECK(fs.list("db").ok());
      return "";
    });
  }
}

TEST_CASE("each call that only looks can fail, by its number") {
  outcomes(3, [](SimFs& fs) {
    auto file = new_file(fs, "db/a", block(1));
    const uint64_t operations = fs.operations();
    Bytes out(1);
    const std::vector<std::function<Status()>> calls = {
        [&] { return fs.open_read("db/a").status(); }, [&] { return file->read_at(0, out).status(); },
        [&] { return file->size().status(); },         [&] { return fs.list("db").status(); },
        [&] { return fs.free_space("db").status(); }, [&] { return fs.open_read("db/missing").status(); }};
    const uint64_t before = fs.reads();
    for (const size_t failing : {1U, 2U, 3U, 4U, 5U, 6U, 9U, 11U}) fs.fail_read_at(before + failing);
    for (const auto& call : calls) CHECK_CODE(call(), Code::kIoError);
    CHECK_CODE(calls[0](), Code::kOk);
    CHECK_CODE(calls[1](), Code::kOk);
    CHECK_CODE(calls[2](), Code::kIoError);
    CHECK_CODE(calls[5](), Code::kNotFound);
    CHECK(fs.reads() == before + 10);
    fs.fail_read_at(0);
    CHECK_CODE(calls[3](), Code::kOk);
    CHECK(fs.operations() == operations);  // looking is no operation, so crash numbers stay the same
    fs.set_unreadable("db/a", true);
    CHECK_CODE(calls[1](), Code::kIoError);
    CHECK_CODE(calls[2](), Code::kOk);
    return "";
  });
}

TEST_CASE("a lock needs an existing folder, and LOCK is a file like any other") {
  const auto seen = outcomes(300, [](SimFs& fs) {
    CHECK_CODE(fs.lock("missing", "me").status(), Code::kNotFound);
    const uint64_t operations = fs.operations();
    auto lock = must(fs.lock("db", "process 7"));
    CHECK(fs.operations() == operations + 1);
    CHECK(must(fs.list("db")) == std::vector<std::string>{"LOCK"});
    CHECK(fs.content("db/LOCK") == bytes_of("process 7"));
    const Status second = fs.lock("db", "me").status();
    CHECK_CODE(second, Code::kLocked);
    CHECK(second.message().find("process 7") != std::string::npos);
    lock.reset();
    lock = must(fs.lock("db", "me"));  // a shorter note leaves nothing of the longer one
    CHECK(fs.content("db/LOCK") == bytes_of("me"));
    fs.power_cut();
    const auto after = fs.content("db/LOCK");
    static_cast<void>(must(fs.lock("db", "after the crash")));
    return !after.has_value() ? "lost" : after == bytes_of("me") ? "kept" : "kept with other content";
  });
  CHECK_SEEN(seen, 20, "lost", "kept", "kept with other content");
}

TEST_CASE("who removes LOCK breaks the lock, as on a real disk") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  auto first = must(fs.lock("db", "first"));
  REQUIRE_OK(fs.remove("db/LOCK"));
  auto second = must(fs.lock("db", "second"));
  first.reset();  // must not free the lock of the other file
  CHECK_CODE(fs.lock("db", "third").status(), Code::kLocked);
}

TEST_CASE("the file of open_read refuses writes, and the disk sees no operation") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  new_file(fs, "db/a", block(1));
  auto file = must(fs.open_read("db/a"));
  const uint64_t operations = fs.operations();
  CHECK_CODE(file->write_at(0, block(2)), Code::kIoError);
  CHECK(fs.operations() == operations);
  CHECK(fs.content("db/a") == block(1));
}

TEST_CASE("the wall clock jumps forward and back, and the steady clock does not notice") {
  SimClock clock;
  const uint64_t wall = clock.wall_ms();
  const uint64_t steady = clock.steady_ms();
  CHECK(wall != steady);
  clock.advance(50);
  CHECK(clock.wall_ms() == wall + 50);
  CHECK(clock.steady_ms() == steady + 50);
  clock.jump_wall(-3'600'000);
  CHECK(clock.wall_ms() == wall + 50 - 3'600'000);
  clock.jump_wall(7'200'000);
  CHECK(clock.wall_ms() == wall + 50 + 3'600'000);
  CHECK(clock.steady_ms() == steady + 50);
}
