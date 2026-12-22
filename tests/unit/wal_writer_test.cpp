// LogWriter: round trips, the order of the syncs, and what happens after an error.
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;
using wal::LogWriter;

namespace {

LogWriter new_log(Fs& fs, uint64_t number = 12, uint64_t epoch = 1, uint64_t first_group = 1,
                  const std::string& folder = "db") {
  return must(LogWriter::create(fs, folder, sample_identity(), number, epoch, first_group));
}

// The operations of the disk since `from`, without their numbers.
std::vector<std::string> operations_since(const SimFs& fs, uint64_t from) {
  std::vector<std::string> out;
  const std::vector<std::string> trace = fs.trace();
  for (size_t i = from; i < trace.size(); ++i) out.push_back(trace[i].substr(trace[i].find(' ') + 1));
  return out;
}

void check_every_call_fails(LogWriter& log) {
  CHECK_CODE(log.append(1, 1, 1, bytes_of("x")).status(), Code::kReadOnly);
  CHECK_CODE(log.sync(), Code::kReadOnly);
  CHECK_CODE(log.seal(1, 1), Code::kReadOnly);
  CHECK_CODE(log.append(1, 1, 1, bytes_of("x")).status(), Code::kReadOnly);
}

}  // namespace

TEST_CASE("payloads around the block size come back unchanged") {
  std::vector<size_t> sizes{0, 1, 63, 64, 65};
  for (const uint64_t blocks : Numbers{1, 2, 3, 256, 257}) {  // 256 blocks are the read buffer
    for (const int64_t extra : {-65, -64, -63, -1, 0, 1, 63}) {
      sizes.push_back(static_cast<size_t>(static_cast<int64_t>(blocks * kBlock) + extra));
    }
  }
  Disk disk;
  auto log = new_log(disk.fs);
  std::vector<Bytes> payloads;
  for (const size_t size : sizes) {
    payloads.push_back(pattern(size, size + 1));
    const uint64_t before = log.size();
    CHECK(must(log.append(2, 100 + payloads.size(), 7, payloads.back())) == payloads.size());
    CHECK(log.size() - before == (64 + size + kBlock - 1) / kBlock * kBlock);
  }
  REQUIRE_OK(log.sync());
  const Read read = disk.read(12);
  REQUIRE_OK(read.status);
  CHECK(read.payloads == payloads);
  CHECK(read.report.groups == sizes.size());
  CHECK(read.report.next_group == sizes.size() + 1);
  CHECK(read.report.last_epoch == 1);
  CHECK(read.report.last_number == 12);
  CHECK(read.report.dropped_file.empty());
  CHECK(read.headers.back().first_seq == 100 + sizes.size());
  CHECK(read.headers.back().count == 2);
  CHECK(read.headers.back().time_ms == 7);
}

TEST_CASE("the largest payload comes back from the real disk, and one byte more is refused") {
  const TempFolder folder;
  Fs& fs = real_env().fs;
  auto log = new_log(fs, 12, 1, 1, folder.path());
  const Bytes largest = pattern(wal::kMaxPayload, 3);
  CHECK(must(log.append(1, 1, 1, largest)) == 1);
  CHECK(must(log.append(1, 2, 1, bytes_of("next"))) == 2);
  REQUIRE_OK(log.sync());
  CHECK_CODE(log.append(1, 3, 1, Bytes(wal::kMaxPayload + 1)).status(), Code::kTooLarge);
  check_every_call_fails(log);
  const Read read = read_folder(fs, 12, 1, 2, folder.path());
  REQUIRE_OK(read.status);
  REQUIRE(read.payloads.size() == 2);
  CHECK(read.payloads[0] == largest);
  CHECK(read.payloads[1] == bytes_of("next"));
}

TEST_CASE("a new log writes its header, syncs the file, and then syncs the folder") {
  Disk disk;
  const uint64_t from = disk.fs.operations();
  static_cast<void>(new_log(disk.fs));
  CHECK(operations_since(disk.fs, from) ==
        std::vector<std::string>{"create db/00000012.wal", "write db/00000012.wal at 0, 4096 bytes",
                                 "sync db/00000012.wal", "sync folder db"});
}

TEST_CASE("a group is one write, and a sync without new groups does nothing") {
  Disk disk;
  auto log = new_log(disk.fs);
  const uint64_t from = disk.fs.operations();
  CHECK_FALSE(log.has_unsynced());
  REQUIRE_OK(log.sync());
  static_cast<void>(must(log.append(1, 1, 1, Bytes(10000))));
  CHECK(log.has_unsynced());
  REQUIRE_OK(log.sync());
  REQUIRE_OK(log.sync());
  CHECK(operations_since(disk.fs, from) ==
        std::vector<std::string>{"write db/00000012.wal at 4096, 12288 bytes", "sync db/00000012.wal"});
}

TEST_CASE("durable_group is the last group that was complete before a good sync started") {
  Disk disk;
  auto log = new_log(disk.fs, 12, 1, 51);
  CHECK(log.durable_group() == 50);
  static_cast<void>(must(log.append(1, 1, 1, {})));  // 51
  static_cast<void>(must(log.append(1, 1, 1, {})));  // 52
  CHECK(log.durable_group() == 50);
  REQUIRE_OK(log.sync());
  CHECK(log.durable_group() == 52);
  static_cast<void>(must(log.append(1, 1, 1, {})));  // 53
  REQUIRE_OK(log.seal(2, 1));                        // 54
  CHECK(log.durable_group() == 54);
  const Read read = disk.read(12, 51);
  REQUIRE_OK(read.status);
  std::vector<uint64_t> stored;
  for (const auto& header : read.headers) stored.push_back(header.durable_group);
  CHECK(stored == std::vector<uint64_t>{50, 50, 52, 53});
}

TEST_CASE("a seal is one empty group between two syncs, and a second seal does nothing") {
  Disk disk;
  auto log = new_log(disk.fs);
  static_cast<void>(must(log.append(1, 1, 1, bytes_of("x"))));
  const uint64_t from = disk.fs.operations();
  REQUIRE_OK(log.seal(2, 9));
  const auto expected = std::vector<std::string>{"sync db/00000012.wal", "write db/00000012.wal at 8192, 4096 bytes",
                                                 "sync db/00000012.wal"};
  CHECK(operations_since(disk.fs, from) == expected);
  REQUIRE_OK(log.seal(2, 9));
  CHECK(operations_since(disk.fs, from) == expected);
  CHECK(log.next_group() == 3);
  static_cast<void>(must(log.append(1, 2, 9, bytes_of("y"))));
  REQUIRE_OK(log.seal(3, 9));
  CHECK(log.next_group() == 5);
}

TEST_CASE("after a failed write every later call fails, and the disk sees no more operations") {
  for (uint64_t seed = 1; seed <= 20; ++seed) {
    Disk disk(seed);
    auto log = new_log(disk.fs);
    static_cast<void>(must(log.append(1, 1, 1, bytes_of("safe"))));
    REQUIRE_OK(log.sync());
    disk.fs.fail_write_at(disk.fs.operations() + 1);
    CHECK_CODE(log.append(1, 2, 1, Bytes(20000)).status(), Code::kIoError);
    const uint64_t operations = disk.fs.operations();
    check_every_call_fails(log);
    CHECK(disk.fs.operations() == operations);
    CHECK(log.durable_group() == 1);
  }
}

TEST_CASE("after a failed sync every later call fails, and nothing calls sync a second time") {
  Disk disk;
  auto log = new_log(disk.fs);
  static_cast<void>(must(log.append(1, 1, 1, bytes_of("x"))));
  disk.fs.fail_sync_at(disk.fs.operations() + 1);
  CHECK_CODE(log.sync(), Code::kIoError);
  const uint64_t operations = disk.fs.operations();
  check_every_call_fails(log);
  CHECK(disk.fs.operations() == operations);
  CHECK(log.durable_group() == 0);
}

TEST_CASE("each step of a seal that fails stops the writer") {
  for (const uint64_t step : Numbers{1, 2, 3}) {
    CAPTURE(step);
    Disk disk;
    auto log = new_log(disk.fs);
    static_cast<void>(must(log.append(1, 1, 1, bytes_of("x"))));
    disk.fs.fail_sync_at(disk.fs.operations() + step);  // the same call makes a write fail
    CHECK_CODE(log.seal(2, 1), Code::kIoError);
    check_every_call_fails(log);
  }
}

TEST_CASE("a disk that is full during a group is an io_error, because a part may be written") {
  Disk disk;
  auto log = new_log(disk.fs);
  disk.fs.set_capacity(2 * kBlock);
  CHECK_CODE(log.append(1, 1, 1, Bytes(3 * kBlock)).status(), Code::kIoError);
  disk.fs.set_capacity(UINT64_MAX);
  check_every_call_fails(log);
}

TEST_CASE("a disk that is full during create leaves no file and the old log goes on, or it is an io_error") {
  int gone = 0;
  int stayed = 0;
  for (uint64_t seed = 1; seed <= 50; ++seed) {
    CAPTURE(seed);
    Disk disk(seed);
    auto log = new_log(disk.fs);
    static_cast<void>(must(log.append(1, 1, 1, bytes_of("one"))));
    REQUIRE_OK(log.sync());
    disk.fs.set_capacity(2 * kBlock + 100);
    const Status status = log.rotate(disk.fs, "db", 13).status();
    const bool stays = disk.fs.content("db/00000013.wal").has_value();
    if (stays) {
      // The full disk refused the remove too. The engine must stop, and the old log sees to it.
      CHECK_CODE(status, Code::kIoError);
      CHECK_CODE(log.append(1, 2, 1, bytes_of("two")).status(), Code::kReadOnly);
      CHECK(status.message().find("remove 00000013.wal after a full disk") != std::string::npos);
    } else {
      CHECK_CODE(status, Code::kResourceExhausted);
      disk.fs.set_capacity(UINT64_MAX);
      static_cast<void>(must(log.append(1, 2, 1, bytes_of("two"))));
      REQUIRE_OK(log.sync());
    }
    ++(stays ? stayed : gone);
    // The removed name can come back. It must not disturb the reading.
    disk.fs.power_cut();
    const Read read = disk.read(12);
    REQUIRE_OK(read.status);
    CHECK(read.numbers() == (stays ? Numbers{1} : Numbers{1, 2}));
  }
  CHECK(gone > 10);
  CHECK(stayed > 5);
}

TEST_CASE("a full disk where the new file cannot be removed is an error that stops the engine") {
  Disk disk;
  disk.fs.set_capacity(100);
  disk.fs.fail_write_at(disk.fs.operations() + 3);  // create, write, remove
  CHECK_CODE(LogWriter::create(disk.fs, "db", sample_identity(), 13, 1, 2).status(), Code::kIoError);
}

TEST_CASE("every other error of create is not resource_exhausted") {
  for (const uint64_t step : Numbers{1, 2, 3, 4}) {
    CAPTURE(step);
    Disk disk;
    disk.fs.fail_sync_at(disk.fs.operations() + step);
    CHECK_CODE(LogWriter::create(disk.fs, "db", sample_identity(), 12, 1, 1).status(), Code::kIoError);
    // After a failed sync nothing is deleted. Without the first step there is no file.
    if (step > 1) CHECK(disk.fs.content("db/00000012.wal").has_value());
  }
  Disk disk;
  auto log = new_log(disk.fs);
  static_cast<void>(must(log.append(1, 1, 1, bytes_of("safe"))));
  REQUIRE_OK(log.sync());
  const Bytes before = *disk.fs.content("db/00000012.wal");
  CHECK_CODE(LogWriter::create(disk.fs, "db", sample_identity(), 12, 1, 1).status(), Code::kAlreadyExists);
  CHECK(disk.fs.content("db/00000012.wal") == before);
  CHECK_CODE(LogWriter::create(disk.fs, "db", sample_identity(), 0, 1, 1).status(), Code::kInvalidArgument);
  CHECK_CODE(LogWriter::create(disk.fs, "db", sample_identity(), 13, 1, 0).status(), Code::kInvalidArgument);
  CHECK_CODE(LogWriter::create(disk.fs, "db", sample_identity(), 13, 1, UINT64_MAX).status(), Code::kInvalidArgument);
}

TEST_CASE("a group without requests is refused, because it would look like a seal") {
  Disk disk;
  auto log = new_log(disk.fs);
  CHECK_CODE(log.append(0, 1, 1, bytes_of("x")).status(), Code::kInvalidArgument);
  check_every_call_fails(log);
}

TEST_CASE("the last group numbers are written and read, and then the log is full") {
  Disk disk;
  const uint64_t last = UINT64_MAX - 1;
  auto log = new_log(disk.fs, 12, UINT64_MAX, last - 1);
  CHECK(must(log.append(1, UINT64_MAX, UINT64_MAX, bytes_of("a"))) == last - 1);
  CHECK(must(log.append(1, UINT64_MAX, UINT64_MAX, bytes_of("b"))) == last);
  REQUIRE_OK(log.sync());
  CHECK(log.durable_group() == last);
  CHECK_FALSE(log.has_unsynced());
  CHECK_CODE(log.append(1, 1, 1, bytes_of("c")).status(), Code::kInternal);
  const Read read = disk.read(12, last - 1, last);
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{last - 1, last});
  CHECK(read.report.next_group == UINT64_MAX);
  CHECK(disk.read(12, last - 1, UINT64_MAX).refused("the manifest says that every group up to 18446744073709551615"));
}
