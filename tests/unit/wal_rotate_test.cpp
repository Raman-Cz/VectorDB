// LogWriter::rotate: the next log file, whose header is a proof that the old one was synced. Also
// the largest size of a log.
#include "wal_test_watched_fs.h"

using namespace vw;
using namespace vw::test;
using wal::LogWriter;

namespace {

LogWriter new_log(Fs& fs) { return must(LogWriter::create(fs, "db", sample_identity(), 12, 7, 41)); }

void check_takes_nothing(LogWriter& log, Fs& fs) {
  CHECK_CODE(log.append(1, 1, 1, bytes_of("x")).status(), Code::kReadOnly);
  CHECK_CODE(log.sync(), Code::kReadOnly);
  CHECK_CODE(log.seal(1, 1), Code::kReadOnly);
  CHECK_CODE(log.rotate(fs, "db", 99).status(), Code::kReadOnly);
}

}  // namespace

TEST_CASE("a rotation continues the group numbers with the same epoch and the same secret") {
  Disk disk;
  auto old = new_log(disk.fs);
  static_cast<void>(must(old.append(1, 1, 1, bytes_of("a"))));
  REQUIRE_OK(old.sync());
  const uint64_t from = disk.fs.operations();
  auto next = must(old.rotate(disk.fs, "db", 15));
  CHECK(disk.fs.operations() == from + 4);  // create, write, sync, sync of the folder
  CHECK(disk.fs.content("db/00000015.wal") == raw_header(15, 7, 42));
  CHECK(next.number() == 15);
  CHECK(next.next_group() == 42);
  CHECK(next.durable_group() == 41);
  CHECK_FALSE(next.has_unsynced());
  CHECK(must(next.append(1, 2, 1, bytes_of("b"))) == 42);
  REQUIRE_OK(next.sync());
  const Read read = disk.read(12, 41, 42);
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{41, 42});
  CHECK(read.headers[1].durable_group == 41);
}

TEST_CASE("no new log starts while groups of the old one are not synced") {
  Disk disk;
  auto log = new_log(disk.fs);
  static_cast<void>(must(log.append(1, 1, 1, bytes_of("a"))));
  const uint64_t operations = disk.fs.operations();
  const auto refused = log.rotate(disk.fs, "db", 13);
  CHECK_CODE(refused.status(), Code::kInternal);
  CHECK(refused.status().message().find("00000012.wal has groups that are not synced") != std::string::npos);
  CHECK(disk.fs.operations() == operations);
  // The engine can correct this.
  REQUIRE_OK(log.sync());
  CHECK(must(log.rotate(disk.fs, "db", 13)).next_group() == 42);
}

TEST_CASE("a new log needs a higher number, because the numbers give the order of the reading") {
  Disk disk;
  auto log = new_log(disk.fs);
  const uint64_t operations = disk.fs.operations();
  for (const uint64_t number : Numbers{0, 11, 12}) CHECK_CODE(log.rotate(disk.fs, "db", number).status(), Code::kInvalidArgument);
  CHECK(disk.fs.operations() == operations);
  CHECK(must(log.append(1, 1, 1, bytes_of("a"))) == 41);
}

TEST_CASE("the old log takes no more groups after a rotation") {
  Disk disk;
  auto log = new_log(disk.fs);
  REQUIRE(log.rotate(disk.fs, "db", 13).ok());
  check_takes_nothing(log, disk.fs);
}

TEST_CASE("after a rotation that failed, the old log takes no more groups") {
  // The new file can exist, and its header says that the old log is complete.
  for (const uint64_t step : Numbers{1, 2, 3, 4}) {
    CAPTURE(step);
    Disk disk;
    auto log = new_log(disk.fs);
    disk.fs.fail_sync_at(disk.fs.operations() + step);
    CHECK_CODE(log.rotate(disk.fs, "db", 13).status(), Code::kIoError);
    check_takes_nothing(log, disk.fs);
  }
}

TEST_CASE("a log that failed cannot rotate") {
  Disk disk;
  auto log = new_log(disk.fs);
  static_cast<void>(must(log.append(1, 1, 1, bytes_of("a"))));
  disk.fs.fail_sync_at(disk.fs.operations() + 1);
  CHECK_CODE(log.sync(), Code::kIoError);
  const uint64_t operations = disk.fs.operations();
  CHECK_CODE(log.rotate(disk.fs, "db", 13).status(), Code::kReadOnly);
  CHECK(disk.fs.operations() == operations);
}

TEST_CASE("a log above 16 GiB is refused before anything in it is read") {
  Disk disk;
  disk.put(Image(10, 3, 1).group(1, 0));
  disk.put(Image(11, 3, 2).group(2, 1));
  for (const uint64_t number : Numbers{10, 11}) {
    WatchedFs fs(disk.fs);
    fs.path = "db/" + wal::log_name(number);
    fs.pretended_size = wal::kMaxLogSize + 1;
    fs.fails_from = 0;  // a read would be an io_error
    const Read read = read_folder(fs, 10, 1, 0);
    CHECK(read.refused(wal::log_name(number) + " has 17179869185 bytes, and a log has at most 17179869184"));
    // The largest size is allowed. Here the read fails, so it was tried.
    fs.pretended_size = wal::kMaxLogSize;
    CHECK_CODE(read_folder(fs, 10, 1, 0).status, Code::kIoError);
  }
}

TEST_CASE("the writer fills a log up to 16 GiB and no further") {
  if (kSample) return;  // the checksums of 16 GiB would take minutes in the debug build
  for (const bool seal : {false, true}) {
    Disk disk;
    WatchedFs fs(disk.fs);
    auto log = must(LogWriter::create(fs, "db", sample_identity(), 12, 7, 41));
    fs.forgets_writes = true;
    // A large group costs the time, not the bytes that the test wants. So the log is filled fast.
    const Bytes large(wal::kMaxPayload);
    while (log.size() + large.size() + kBlock <= wal::kMaxLogSize) REQUIRE(log.append(1, 1, 1, large).ok());
    REQUIRE(log.append(1, 1, 1, Bytes(wal::kMaxLogSize - log.size() - 64)).ok());
    CHECK(log.size() == wal::kMaxLogSize);
    REQUIRE_OK(log.sync());
    const Status full = seal ? log.seal(1, 1) : log.append(1, 1, 1, {}).status();
    CHECK_CODE(full, Code::kInternal);
    CHECK(full.message().find("00000012.wal is full") != std::string::npos);
    CHECK(log.size() == wal::kMaxLogSize);
  }
}
