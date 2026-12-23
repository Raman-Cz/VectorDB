// How long somebody waits for the background threads, and how long they wait after an error.
#include <algorithm>
#include <chrono>
#include <functional>
#include <future>
#include <optional>
#include <thread>

#include "engine/committer.h"
#include "engine/jobs.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

using std::chrono::milliseconds;
using std::chrono::seconds;

// The answer of a call that needs the committer, or nothing if there is none after 10 seconds. Then
// the close ends the call.
std::optional<Status> answer_of(Threaded& t, const std::function<Status()>& call) {
  std::future<Status> answer = std::async(std::launch::async, call);
  if (answer.wait_for(seconds(10)) == std::future_status::ready) return answer.get();
  static_cast<void>(t.db->close());
  return std::nullopt;
}

void put_and_flush(Threaded& t) {
  std::vector<Row> rows;
  for (int i = 1; i <= 5; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(t.db->put("docs", rows));
  must(t.db->flush());
}

}  // namespace

TEST_CASE("a check and a backup wake a committer that sleeps") {
  Threaded t(threaded(1 << 20));
  put_and_flush(t);
  // After its last look for a merge, the committer sleeps for up to a minute.
  std::this_thread::sleep_for(milliseconds(2 * kLookAfterMs));
  const auto check = answer_of(t, [&] { return t.db->check(); });
  REQUIRE(check.has_value());
  REQUIRE_OK(*check);
  std::this_thread::sleep_for(milliseconds(2 * kLookAfterMs));
  const auto backup = answer_of(t, [&] { return t.db->backup("copy"); });
  REQUIRE(backup.has_value());
  REQUIRE_OK(*backup);
}

TEST_CASE("a check and a backup get an answer from a read-only database") {
  Threaded t(threaded(1 << 20));
  put_and_flush(t);
  t.fs.fail_sync_at(t.fs.operations() + 2);
  CHECK_FALSE(t.db->put("docs", {numbered_row("late", 1)}).ok());
  REQUIRE(t.db->stats().read_only);
  CHECK(answer_of(t, [&] { return t.db->check(); }).has_value());
  const auto backup = answer_of(t, [&] { return t.db->backup("copy"); });
  REQUIRE(backup.has_value());
  CHECK_FALSE(backup->ok());  // it cannot make the log safe
}

TEST_CASE("a merge that fails is not tried again at once") {
  Threaded t(threaded(1 << 20));
  put_and_flush(t);
  std::string file;
  for (const std::string& name : must(t.fs.list("db"))) {
    if (name.ends_with(".seg")) file = "db/" + name;
  }
  const Bytes bytes = t.fs.content(file).value();
  const std::string text = "word4 all";
  const auto at = std::ranges::search(bytes, text).begin() - bytes.begin();
  REQUIRE(t.fs.flip_bit(file, static_cast<uint64_t>(at) * 8));
  must(t.db->remove("docs", {"r1"}));  // 20% of the rows, so the segment is rewritten
  REQUIRE(becomes_true([&] { return !t.db->stats().job_error.empty(); }));
  const uint64_t reads = t.fs.reads();
  std::this_thread::sleep_for(milliseconds(kRetryAfterMs / 2));
  CHECK(t.fs.reads() - reads < 100);  // one more try at most
  CHECK_FALSE(t.db->stats().read_only);
}
