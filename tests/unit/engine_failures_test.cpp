// Failures of the disk and of the memory, and what the caller learns about them (docs/DESIGN.md
// sections 4, 7 and 8).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "engine/committer.h"
#include "engine_test_gate.h"
#include "engine_test_secret.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

// Opens the folder in a thread, because a mistake would make the open wait for ever. Empty: it did
// not come back within ten seconds. Then the thread stays behind, and the test has failed.
std::optional<Status> open_with_limit(Env& env, const Options& options) {
  struct Shared {
    std::mutex mutex;
    std::condition_variable done;
    std::optional<Status> answer;
  };
  const auto shared = std::make_shared<Shared>();
  std::thread([shared, &env, options] {
    const Status status = Database::open(env, "db", options).status();
    std::lock_guard guard(shared->mutex);
    shared->answer = status;
    shared->done.notify_all();
  }).detach();
  std::unique_lock lock(shared->mutex);
  shared->done.wait_for(lock, std::chrono::seconds(10), [&] { return shared->answer.has_value(); });
  return shared->answer;
}

// Runs `work` until it is ok, with enough time between two tries. No error may end the writing.
template <typename Work>
void until_ok(GateMachine& m, const Work& work) {
  for (int tries = 0; tries < 5; ++tries) {
    const Status status = work();
    REQUIRE_FALSE(m.db->stats().read_only);
    if (status.ok()) return;
    CAPTURE(status.to_string());
    CHECK((status.code() == Code::kResourceExhausted || status.code() == Code::kIoError));
    m.clock.advance(2 * kRetryAfterMs);
    static_cast<void>(m.db->flush());  // after a failed flush, puts wait for one that works
  }
  FAIL("it never works");
}

// Flushes, a purge that writes a segment again, and graphs.
void all_background_work(GateMachine& m) {
  for (int part = 0; part < 3; ++part) {
    std::vector<Row> rows;
    for (int i = 0; i < 60; ++i) rows.push_back(numbered_row(std::to_string(part) + "/" + std::to_string(i), i));
    rows.push_back(numbered_row("in every part", part));
    until_ok(m, [&] { return m.db->put("docs", rows).status(); });
    until_ok(m, [&] { return m.db->flush().status(); });
  }
  until_ok(m, [&] { return m.db->purge().status(); });
  for (int i = 0; i < 100 && !m.db->possible_steps().empty(); ++i) {
    until_ok(m, [&] { return m.db->run_step(m.db->possible_steps().front()); });
  }
}

}  // namespace

TEST_CASE("close() tells that a sync has failed, also when it failed long before") {
  for (const bool failed_before : {false, true}) {
    CAPTURE(failed_before);
    GateMachine m;
    must(m.db->put("docs", {numbered_row("a", 1)}, Durability::kOs));
    m.fs.set([](const std::string& what, const std::string& path) {
      return what == "sync" && path.ends_with(".wal") ? Status(Code::kIoError, "the test fails this sync") : Status();
    });
    if (failed_before) {
      CHECK_FALSE(m.db->run_step(Step::kLogSync).ok());
      REQUIRE(m.db->stats().read_only);
    }
    const Status closed = m.db->close();
    CHECK_FALSE(closed.ok());
    CHECK(closed.message().find("the test fails this sync") != std::string::npos);
    REQUIRE_OK(m.db->close());  // the second call does nothing
  }
}

TEST_CASE("an open that runs out of memory gives an error, and the folder can be opened again") {
  GateMachine m;
  must(m.db->put("docs", {numbered_row("a", 1)}));
  REQUIRE_OK(m.db->close());
  m.db.reset();
  for (const std::string where : {"lock", "list", "open_read", "read", "create", "write", "sync", "rename", "remove", "sync_folder"}) {
    CAPTURE(where);
    int calls = 0;
    m.fs.set([&](const std::string& what, const std::string&) {
      if (what == where && calls++ == 0) throw std::bad_alloc();
      return Status();
    });
    const auto first = open_with_limit(m.env, m.options);
    REQUIRE(first.has_value());
    CHECK(calls > 0);
    if (where == "remove") {
      REQUIRE_OK(*first);  // an old file that stays is no reason to fail
    } else {
      CHECK_CODE(*first, Code::kResourceExhausted);
    }
    m.fs.open_all();
    const auto second = open_with_limit(m.env, m.options);
    REQUIRE(second.has_value());
    REQUIRE_OK(*second);
  }
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().collections.at("docs").rows == 1);
}

TEST_CASE("a file that cannot be created or opened stops no writing, and the work is done later") {
  Options options = manual_options();
  options.graph_min_rows = 50;
  GateMachine expected(options);
  all_background_work(expected);
  REQUIRE(expected.count(".graph") > 0);
  const std::string rows = contents(*expected.db);
  const std::vector<std::pair<std::string, std::string>> calls = {
      {"create", ".wal"}, {"create", ".seg"}, {"create", ".graph"}, {"create", "MANIFEST.tmp"}, {"open_read", ".seg"}, {"open_read", ".graph"}};
  for (const auto& [name, ending] : calls) {
    CAPTURE(name);
    CAPTURE(ending);
    int refused = 0;
    for (int number = 1; refused == number - 1; ++number) {
      CAPTURE(number);
      GateMachine m(options);
      int seen = 0;
      m.fs.set([&](const std::string& what, const std::string& path) {
        if (what != name || !path.ends_with(ending) || ++seen != number) return Status();
        ++refused;
        return Status(Code::kIoError, "too many open files");
      });
      all_background_work(m);
      m.fs.open_all();  // a read of a text also opens the segment
      CHECK(contents(*m.db) == rows);
      CHECK(m.count(".graph") == expected.count(".graph"));
      CHECK(m.count(".seg") == expected.count(".seg"));  // nothing is left behind
      REQUIRE_OK(m.open());
      CHECK(contents(*m.db) == rows);
    }
    CHECK(refused > 0);
  }
}

TEST_CASE("a file that a failed create leaves behind is deleted, or the writing ends") {
  for (const bool can_delete : {true, false}) {
    CAPTURE(can_delete);
    GateMachine m;
    must(m.db->put("docs", {numbered_row("a", 1)}));
    std::string left;
    m.fs.set([&](const std::string& what, const std::string& path) {
      if (what == "create" && path.ends_with(".wal") && left.empty()) {
        left = path;
        must(m.disk.create(path));
        return Status(Code::kIoError, "the test fails after the create");
      }
      return what == "remove" && path == left && !can_delete ? Status(Code::kIoError, "the test refuses it") : Status();
    });
    CHECK_FALSE(m.db->flush().ok());
    REQUIRE_FALSE(left.empty());
    CHECK(m.disk.content(left).has_value() == !can_delete);
    CHECK(m.db->stats().read_only == !can_delete);
    m.fs.open_all();
    REQUIRE_OK(m.open());
    must(m.db->put("docs", {numbered_row("b", 2)}));
    must(m.db->flush());
    REQUIRE_OK(m.open());
    CHECK(m.db->stats().collections.at("docs").rows == 2);
  }
}

TEST_CASE("flush() returns at once when the flush worker fails") {
  GateMachine m(threaded(64 << 20));
  must(m.db->put("docs", {numbered_row("a", 1)}));
  m.fs.set([](const std::string& what, const std::string& path) {
    if (what != "sync" || !path.ends_with(".seg")) return Status();
    // All timers of the committer end within one second. After that it sleeps for one minute, and
    // only the flush worker can wake the caller.
    std::this_thread::sleep_for(std::chrono::milliseconds(2 * kSyncAfterMs));
    return Status(Code::kIoError, "the test fails this sync");
  });
  std::atomic<bool> returned{false};
  Status flushed;
  std::thread caller([&] {
    flushed = m.db->flush().status();
    returned = true;
  });
  CHECK(becomes_true([&] { return returned.load(); }));  // otherwise it waits for one minute
  caller.join();
  CHECK_CODE(flushed, Code::kReadOnly);
}
