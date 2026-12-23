// Failures of the disk and of the memory, and what the caller learns about them (docs/DESIGN.md
// sections 4, 7 and 8).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <new>
#include <optional>
#include <thread>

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
    CHECK_CODE(*first, Code::kResourceExhausted);
    m.fs.open_all();
    const auto second = open_with_limit(m.env, m.options);
    REQUIRE(second.has_value());
    REQUIRE_OK(*second);
  }
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().collections.at("docs").rows == 1);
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
