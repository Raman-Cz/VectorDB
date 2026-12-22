// read_logs: one test for each rule of "Reading at open" and for each case that needed a decision.
// The files are built by hand, so that a test can hold bytes that our writer never writes.
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;

namespace {
// Passes the result on if the log was read to its end.
Read nothing_dropped(const Read& read) {
  REQUIRE_OK(read.status);
  CHECK(read.report.dropped_file.empty());
  CHECK(read.report.dropped_bytes == 0);
  return read;
}
}  // namespace

TEST_CASE("groups go on across files, and files with another ending or a lower number are ignored") {
  Disk disk;
  disk.put("00000009.wal", pattern(9000, 1));
  disk.put("00000011.seg", pattern(9000, 2));
  disk.put("13.wal", pattern(9000, 3));
  disk.put(Image(10, 3, 1).group(1, 0).group(2, 1));
  disk.put(Image(14, 3, 3).group(3, 2));
  const Read read = nothing_dropped(disk.read(10));
  CHECK(read.numbers() == Numbers{1, 2, 3});
  CHECK(read.report.next_group == 4);
  CHECK(read.report.last_number == 14);
  CHECK(read.report.last_epoch == 3);
}

TEST_CASE("files are read in the order of their numbers, not of their names") {
  Disk disk;
  disk.put(Image(99999999, 1, 1).group(1, 0));
  disk.put(Image(100000000, 1, 2).group(2, 1));
  CHECK(nothing_dropped(disk.read(99999999)).numbers() == Numbers{1, 2});
}

TEST_CASE("arguments that no manifest holds are refused") {
  Disk disk;
  CHECK_CODE(disk.read(0).status, Code::kInvalidArgument);
  CHECK_CODE(disk.read(1, 0).status, Code::kInvalidArgument);
}

TEST_CASE("a missing oldest log is damage, also if newer logs exist") {
  Disk disk;
  CHECK(disk.read(10).refused("00000010.wal is missing"));
  disk.put(Image(11, 1, 1).group(1, 0));
  const Read read = disk.read(10);
  CHECK(read.refused("00000010.wal is missing"));
  CHECK(read.headers.empty());
}

TEST_CASE("a file with only a header is an empty log") {
  const Read read = nothing_dropped(read_images({Image(10, 3, 51)}, 51, 50));
  CHECK(read.headers.empty());
  CHECK(read.report.next_group == 51);
  CHECK(read.report.last_epoch == 3);
}

TEST_CASE("an empty or broken newest file without groups is ignored") {
  for (const Bytes& bytes : {Bytes(), Bytes(100, 1), Bytes(kBlock), Bytes(3 * kBlock), pattern(kBlock, 1),
                             Image(11, 3, 2).cut(kBlock - 1).bytes(), Image(11, 3, 2).damage_header().bytes()}) {
    CAPTURE(bytes.size());
    Disk disk;
    disk.put(Image(10, 3, 1).group(1, 0));
    disk.put("00000011.wal", bytes);
    disk.put(Image(12, 4, 2));
    const Read read = nothing_dropped(disk.read(10));
    CHECK(read.numbers() == Numbers{1});
    CHECK(read.report.last_number == 12);
  }
}

TEST_CASE("the oldest log cannot be ignored, because the manifest saw its complete header") {
  for (const Bytes& bytes : {Bytes(), Bytes(kBlock), Image(10, 3, 1).damage_header().bytes()}) {
    Disk disk;
    disk.put("00000010.wal", bytes);
    disk.put(Image(11, 4, 1));
    const Read read = disk.read(10);
    CHECK(read.refused("header of the oldest live log 00000010.wal"));
  }
}

TEST_CASE("a broken header with a valid group in any block is damage") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0), Image(11, 3, 2).damage_header().add(pattern(9000, 1)).group(2, 1)});
  CHECK(read.refused("header of 00000011.wal"));
  CHECK(read.refused("group 2 is in 00000011.wal at byte 16384"));
}

TEST_CASE("a complete header of another database, number, version or feature is refused") {
  const auto with_change = [](size_t position, uint8_t value) {
    Bytes file = Image(11, 3, 2).bytes();
    file[position] = value;
    repair_header(file);
    Disk disk;
    disk.put(Image(10, 3, 1).group(1, 0));
    disk.put("00000011.wal", file);
    return disk.read(10);
  };
  CHECK(with_change(16, 1).status.ok());  // a writer flag does not concern a reader
  CHECK(with_change(8, 2).refused("00000011.wal does not belong here: it has format version 2"));
  CHECK(with_change(8, 0).refused("format version 0"));
  CHECK(with_change(12, 4).refused("reader flags 4"));
  CHECK(with_change(24, 99).refused("another database"));
  CHECK(with_change(40, 9).refused("written as 00000009.wal"));
  CHECK(with_change(56, 0).refused("first group number"));
}

TEST_CASE("the first group of the oldest log must be the one in the manifest") {
  CHECK(read_images({Image(10, 3, 5).group(5, 4)}, 4).refused("starts with group 5, but the manifest says group 4"));
  CHECK(read_images({Image(10, 3, 5).group(5, 4)}, 6).refused("starts with group 5, but the manifest says group 6"));
  CHECK(read_images({Image(10, 3, 5).group(5, 4)}, 5).status.ok());
}

TEST_CASE("a torn last group is dropped and reported") {
  const Image image = Image(10, 3, 1).group(1, 0).group(2, 1, pattern(6000, 1)).damage(1);
  const Read read = read_images({image}, 1, 1);
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{1});
  CHECK(read.report.dropped_file == "00000010.wal");
  CHECK(read.report.dropped_at == image.start(1));
  CHECK(read.report.dropped_bytes == 64 + 6000);
}

TEST_CASE("the size of a torn end counts all later files, without zeros at the end") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0).damage(0).add(Bytes(50000)), Image(11, 4, 2)});
  REQUIRE_OK(read.status);
  CHECK(read.headers.empty());
  CHECK(read.report.dropped_bytes == 64 + 7 + kBlock);
  const Read zeros = read_images({Image(10, 3, 1).group(1, 0).add(Bytes(50000))});
  REQUIRE_OK(zeros.status);
  CHECK(zeros.report.dropped_file == "00000010.wal");  // the length says that a group was on its way
  CHECK(zeros.report.dropped_bytes == 0);
}

TEST_CASE("a later group that was written after a sync proves the damage") {
  const Image image = Image(10, 3, 1).group(1, 0).group(2, 1).group(3, 2).damage(1);
  const Read read = read_images({image});
  CHECK(read.refused("group 2 is damaged or missing in 00000010.wal at byte 8192"));
  CHECK(read.refused("group 3 in 00000010.wal at byte 12288"));
}

TEST_CASE("a later group that was written before the sync proves nothing") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0).group(2, 1).group(3, 1).group(4, 1).damage(1)});
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{1});
}

TEST_CASE("a proof in a later file counts") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0).damage(0), Image(11, 4, 1).group(1, 0).group(2, 1)});
  CHECK(read.refused("group 2 in 00000011.wal at byte 8192"));
}

TEST_CASE("a header of the same epoch proves that everything before it was synced") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0).group(2, 0).damage(1), Image(11, 3, 3)});
  CHECK(read.refused("group 2 is damaged or missing in 00000010.wal at byte 8192"));
  CHECK(read.refused("header of 00000011.wal"));
}

TEST_CASE("a header of a newer epoch proves nothing, because an open that did not finish wrote it") {
  const Read torn = read_images({Image(10, 3, 1).group(1, 0).group(2, 1).damage(1), Image(11, 4, 3)});
  REQUIRE_OK(torn.status);
  CHECK(torn.numbers() == Numbers{1});
  CHECK(torn.report.last_epoch == 4);
  // The same, but group 2 left no trace at all.
  const Read gone = read_images({Image(10, 3, 1).group(1, 0), Image(11, 4, 3), Image(12, 5, 2)});
  REQUIRE_OK(gone.status);
  CHECK(gone.numbers() == Numbers{1});
  CHECK(gone.report.dropped_file == "00000010.wal");
  CHECK(gone.report.dropped_at == 8192);
  CHECK(gone.report.last_epoch == 5);
}

TEST_CASE("a bad group exactly at the end of a file is damage if the next file goes on") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0).group(2, 1).cut(8192), Image(11, 3, 3).group(3, 2)});
  CHECK(read.refused("group 2 is damaged or missing in 00000010.wal at byte 8192"));
}

TEST_CASE("a missing file in the middle is damage") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0), Image(14, 3, 4).group(4, 3)});
  CHECK(read.refused("header of 00000014.wal says that every group before 4 was synced"));
}

TEST_CASE("two files with the same first group are fine if the first one has no groups") {
  const Read read = nothing_dropped(read_images({Image(10, 3, 1).group(1, 0), Image(11, 3, 2), Image(12, 4, 2)}));
  CHECK(read.numbers() == Numbers{1});
  CHECK(read.report.next_group == 2);
}

TEST_CASE("two files that both hold the same group number are damage") {
  CHECK(read_images({Image(10, 3, 1).group(1, 0), Image(11, 3, 1).group(1, 0)}).refused("already used"));
  CHECK(read_images({Image(10, 3, 1).group(1, 0), Image(11, 4, 1)}).refused("already used"));
}

TEST_CASE("damaged bytes behind the last group of a file that was complete are damage") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0).add(pattern(500, 1)), Image(11, 3, 2).group(2, 1)});
  CHECK(read.refused("00000010.wal at byte 8192 has damaged bytes"));
}

TEST_CASE("a valid group with a number that is too high is damage, whatever it says about syncs") {
  for (const uint64_t durable : Numbers{1, 2, 3}) {
    const Read read = read_images({Image(10, 3, 1).group(1, 0).group(4, durable)});
    CHECK(read.refused("00000010.wal at byte 8192 holds group 4, expected group 2"));
  }
}

TEST_CASE("a valid group with a number that is too low is a bad group like any other") {
  const Read alone = read_images({Image(10, 3, 1).group(1, 0).group(2, 1).group(1, 0)});
  REQUIRE_OK(alone.status);
  CHECK(alone.numbers() == Numbers{1, 2});
  CHECK(read_images({Image(10, 3, 1).group(1, 0).group(2, 1).group(1, 0).group(4, 3)}).refused("group 4 in 00000010.wal at byte 16384"));
}

TEST_CASE("the epoch of a group must be the one in the header of its file") {
  const Read read = read_images({Image(10, 3, 1).group(1, 0).group_of_epoch(2, 2, 1)});
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{1});
  // Such a group is no proof either.
  CHECK(read_images({Image(10, 3, 1).group(1, 0).group(2, 1).group_of_epoch(2, 9, 8).damage(1)}).status.ok());
}

TEST_CASE("the manifest proves that groups up to safe_group existed") {
  const Image complete = Image(10, 3, 1).group(1, 0).group(2, 1);
  CHECK(read_images({complete}, 1, 2).status.ok());
  const Read missing = read_images({complete}, 1, 3);
  CHECK(missing.refused("group 3 is damaged or missing in 00000010.wal at byte 12288"));
  CHECK(missing.refused("the manifest says that every group up to 3 was synced"));
  const Image torn = Image(10, 3, 1).group(1, 0).group(2, 1).damage(1);
  CHECK(read_images({torn}, 1, 1).status.ok());
  CHECK(read_images({torn}, 1, 2).refused("the manifest says that every group up to 2 was synced"));
  CHECK(read_images({Image(10, 3, 51)}, 51, 51).refused("the manifest says that every group up to 51 was synced"));
}

TEST_CASE("a payload that contains a valid group of this database is only data") {
  // The inner group starts on a block boundary and says that group 90 was safe.
  Bytes payload(kBlock - 64);
  const Bytes inner = raw_group({1, 3, 91, 1, 90, 1}, bytes_of("restored"));
  payload.insert(payload.end(), inner.begin(), inner.end());
  payload.resize(3 * kBlock);
  const Read whole = nothing_dropped(read_images({Image(10, 3, 1).group(1, 0, payload)}));
  CHECK(whole.numbers() == Numbers{1});
  // Group 2 is torn. The inner group lies in the valid group 3, so it is not a proof.
  const Read inside_valid = read_images({Image(10, 3, 1).group(1, 0).group(2, 1).group(3, 1, payload).damage(1)});
  REQUIRE_OK(inside_valid.status);
  CHECK(inside_valid.numbers() == Numbers{1});
  // Known limit: inside the torn group itself nothing tells it from a real group. We refuse.
  CHECK(read_images({Image(10, 3, 1).group(1, 0).group(2, 1, payload).damage(1)}).refused("group 91 in 00000010.wal at byte 12288"));
}

TEST_CASE("a payload that a user made up cannot look like a group") {
  // Correct magic, epoch and numbers. The user does not know the secret and leaves it out.
  Bytes payload(kBlock - 64);
  ByteWriter fake;
  fake.put_bytes(as_bytes("vwlg"));
  const Bytes real = raw_group({1, 3, 91, 1, 90, 1}, bytes_of("fake"));
  fake.put(crc32c(ByteSpan(real).subspan(8)));
  fake.put_bytes(ByteSpan(real).subspan(8));
  payload.insert(payload.end(), fake.span().begin(), fake.span().end());
  // The real writer stores it, so writer and reader agree about the checksum. Then group 2 is torn.
  Disk disk;
  auto log = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 10, 3, 1));
  REQUIRE(log.append(1, 1, 1, bytes_of("one")).ok());
  REQUIRE(log.append(1, 2, 1, payload).ok());
  disk.fs.overwrite("db/00000010.wal", 2 * kBlock, Bytes(kBlock));
  const Read read = disk.read(10);
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{1});
}

TEST_CASE("an error of the caller ends the reading and comes back unchanged") {
  Disk disk;
  disk.put(Image(10, 3, 1).group(1, 0).group(2, 1).group(3, 2));
  int calls = 0;
  const auto result = wal::read_logs(disk.fs, "db", sample_identity(), 10, 1, 0, [&](const wal::GroupHeader&, ByteSpan) {
    return ++calls == 2 ? Status(Code::kResourceExhausted, "no memory") : Status();
  });
  CHECK(calls == 2);
  CHECK(result.status().code() == Code::kResourceExhausted);
  CHECK(result.status().message() == "no memory");
}

TEST_CASE("reading changes nothing on the disk") {
  Disk disk;
  disk.put(Image(10, 3, 1).group(1, 0).group(2, 1).damage(1));
  disk.put("00000011.wal", pattern(100, 1));
  const uint64_t operations = disk.fs.operations();
  REQUIRE_OK(disk.read(10).status);
  CHECK(disk.fs.operations() == operations);
}
