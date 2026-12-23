// The log writer without memory: before the write, nothing has changed. After it, the log takes no
// more groups.
#include <new>
#include <optional>

#include "failing_new.h"
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;
using wal::LogWriter;

TEST_CASE("a group whose copy finds no memory changes nothing, and the log goes on") {
  int refused = 0;
  int ended = 0;
  bool enough = false;
  for (int64_t number = 1; !enough; ++number) {
    CAPTURE(number);
    REQUIRE(number < 1000);
    Disk disk;
    auto log = must(LogWriter::create(disk.fs, "db", sample_identity(), 12, 1, 1));
    static_cast<void>(must(log.append(1, 1, 1, bytes_of("before"))));
    const uint64_t operations = disk.fs.operations();
    const Bytes payload(10'000);
    std::optional<Status> answer;  // empty: an exception has left the call
    {
      FailingNew one(number);
      try {
        answer = log.append(1, 2, 1, payload).status();
      } catch (const std::bad_alloc&) {
      }
      enough = !FailingNew::happened();
    }
    if (!answer.has_value()) {  // from the disk, so the write can have happened
      ++ended;
      CHECK_CODE(log.append(1, 2, 1, bytes_of("later")).status(), Code::kReadOnly);
      CHECK_CODE(log.sync(), Code::kReadOnly);
      continue;
    }
    const bool written = answer->ok();
    if (!written) {
      ++refused;
      CHECK_CODE(*answer, Code::kResourceExhausted);
      CHECK(disk.fs.operations() == operations);
      CHECK(log.next_group() == 2);
    }
    const uint64_t last = must(log.append(1, written ? 3 : 2, 1, bytes_of("after")));
    CHECK(last == (written ? 3 : 2));
    REQUIRE_OK(log.seal(written ? 4 : 3, 1));
    const auto read = disk.read(12, 1, last);
    REQUIRE_OK(read.status);
    REQUIRE(read.payloads.size() >= last);
    CHECK(read.payloads[0] == bytes_of("before"));
    CHECK(read.payloads[last - 1] == bytes_of("after"));
  }
  CHECK(refused > 0);
  CHECK(ended > 0);
}
