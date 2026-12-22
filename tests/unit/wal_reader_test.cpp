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

TEST_CASE("an empty or broken newest file that is not longer than a header is ignored") {
  for (const Bytes& bytes : {Bytes(), Bytes(100, 1), Bytes(kBlock), pattern(kBlock, 1),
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
    CHECK(read.refused("the header of the oldest live log 00000010.wal is wrong"));
  }
}

TEST_CASE("a broken header in a longer log is damage, also if no group is left in it") {
  // Five groups were confirmed in this file. Then its whole content was lost.
  const Bytes lost = Image(11, 3, 2).group(2, 1).group(3, 2).group(4, 3).group(5, 4).group(6, 5).bytes();
  for (const Bytes& bytes : {Bytes(lost.size()), pattern(lost.size(), 1), Bytes(kBlock + 1),
                             Image(11, 3, 2).damage_header().add(Bytes(1)).bytes(), Image(11, 3, 2).damage_header().group(2, 1).bytes()}) {
    CAPTURE(bytes.size());
    Disk disk;
    disk.put(Image(10, 3, 1).group(1, 0));
    disk.put("00000011.wal", bytes);
    const std::string size = std::to_string(bytes.size());
    CHECK(disk.read(10).refused("the header of 00000011.wal is wrong"));
    CHECK(disk.read(10).refused("It was complete once, because the file has " + size + " bytes"));
    // The same behind a torn end.
    disk.fs.overwrite("db/00000010.wal", kBlock, Bytes(kBlock));
    CHECK(disk.read(10).refused("It was complete once, because the file has " + size + " bytes"));
  }
}

TEST_CASE("a complete header of another version or with an unknown feature is refused, also without a group") {
  // The number 9 is the header of a removed log. An unknown version is refused there too.
  for (const auto& [number, blocks_behind] : std::vector<std::pair<uint64_t, uint64_t>>{{11, 0}, {11, 1}, {9, 0}, {9, 1}}) {
    const auto with_change = [&](size_t position, uint8_t value) {
      Bytes file = Image(number, 3, 2).bytes();
      file[position] = value;
      repair_header(file);
      file.resize(file.size() + blocks_behind * kBlock);
      Disk disk;
      disk.put(Image(10, 3, 1).group(1, 0));
      disk.put("00000011.wal", file);
      return disk.read(10);
    };
    CAPTURE(number);
    CHECK(with_change(8, 2).refused("00000011.wal is not readable: it has format version 2"));
    CHECK(with_change(8, 0).refused("format version 0"));
    CHECK(with_change(12, 4).refused("reader flags 4"));
    if (number != 11) continue;
    CHECK(with_change(16, 1).status.ok());  // a writer flag does not concern a reader
    CHECK(with_change(56, 0).refused("first group number"));
  }
}

namespace {

struct OldHeader {
  std::string problem;  // what the reader says about it
  Bytes bytes;
};
// What the first block of a new log can show after a power cut: the header of a removed log.
std::vector<OldHeader> headers_of_removed_logs() {
  wal::Identity other = sample_identity();
  other.database_id[5] ^= 1;
  return {{"it was written as 00000009.wal", raw_header(9, 3, 1)},
          {"it was written as 00000012.wal", raw_header(12, 3, 2)},
          {"it belongs to another database", raw_header(11, 3, 2, other)},
          {"it belongs to another database", raw_header(9, 3, 2, other)}};
}

}  // namespace

TEST_CASE("a new log that shows the header of a removed log is ignored") {
  for (const OldHeader& old : headers_of_removed_logs()) {
    CAPTURE(old.problem);
    Disk disk;
    disk.put(Image(10, 3, 1).group(1, 0).group(2, 1));
    disk.put("00000011.wal", old.bytes);
    const Read newest = nothing_dropped(disk.read(10));
    CHECK(newest.numbers() == Numbers{1, 2});
    CHECK(newest.report.next_group == 3);
    CHECK(newest.report.last_number == 11);
    disk.put(Image(12, 4, 3).group(3, 2));  // the next open has gone on after it
    CHECK(nothing_dropped(disk.read(10)).numbers() == Numbers{1, 2, 3});
    // The same behind several logs, and behind a torn end.
    disk.put("00000013.wal", old.bytes);
    CHECK(nothing_dropped(disk.read(10)).numbers() == Numbers{1, 2, 3});
    disk.fs.overwrite("db/00000012.wal", kBlock, Bytes(kBlock));
    const Read torn = disk.read(10);
    REQUIRE_OK(torn.status);
    CHECK(torn.numbers() == Numbers{1, 2});
    CHECK(torn.report.dropped_file == "00000012.wal");
    CHECK(torn.report.dropped_bytes == kBlock);
  }
}

TEST_CASE("the oldest log cannot show the header of another log, because its own was synced") {
  for (const OldHeader& old : headers_of_removed_logs()) {
    Disk disk;
    disk.put("00000011.wal", old.bytes);
    CHECK(disk.read(11).refused("the header of the oldest live log 00000011.wal is wrong: " + old.problem));
  }
}

TEST_CASE("a log with more than a header is refused with both names if the header is of another log") {
  for (const OldHeader& old : headers_of_removed_logs()) {
    for (const uint64_t more : Numbers{1, kBlock}) {
      Bytes file = old.bytes;
      file.resize(file.size() + more);
      Disk disk;
      disk.put(Image(10, 3, 1).group(1, 0));
      disk.put("00000011.wal", file);
      CHECK(disk.read(10).refused("the header of 00000011.wal is wrong: " + old.problem + ". It was complete once"));
      CHECK(disk.read(11).refused("the header of the oldest live log 00000011.wal is wrong: " + old.problem));
    }
  }
}

// An open that did not finish made 00000014.wal with epoch 4, and a power cut took the name away.
// The next open had epoch 5 and came to number 14 again. The power went before the header was safe.
TEST_CASE("a new log that shows an old header with its own number hides nothing and is no damage") {
  const auto read_with = [](uint64_t first_group_in_old_header, bool torn) {
    Image served = Image(12, 5, 3).group(3, 2).group(4, 3).group(5, 4);
    if (torn) served.damage(2);
    return read_images({served, Image(14, 4, first_group_in_old_header)}, 3);
  };
  for (const uint64_t lower : Numbers{1, 3, 5}) {
    CHECK(nothing_dropped(read_with(lower, false)).numbers() == Numbers{3, 4, 5});
  }
  CHECK(nothing_dropped(read_with(6, false)).numbers() == Numbers{3, 4, 5});
  // The old open had read a group that was never synced. The end looks torn, but nothing is lost.
  const Read higher = read_with(7, false);
  REQUIRE_OK(higher.status);
  CHECK(higher.numbers() == Numbers{3, 4, 5});
  CHECK(higher.report.dropped_at == 4 * kBlock);
  for (const uint64_t any : Numbers{1, 4, 5, 6, 7}) {
    const Read behind_torn_end = read_with(any, true);
    REQUIRE_OK(behind_torn_end.status);
    CHECK(behind_torn_end.numbers() == Numbers{3, 4});
    CHECK(behind_torn_end.report.dropped_file == "00000012.wal");
    CHECK(behind_torn_end.report.dropped_bytes == 64 + 7 + kBlock);
  }
}

TEST_CASE("an ignored log does not change what the logs around it prove") {
  // 13 shows an old header. 14 says that group 2 was safe, with the epoch of 12.
  const Image served = Image(12, 5, 1).group(1, 0).group(2, 1).damage(1);
  const Read read = read_images({served, Image(13, 4, 1), Image(14, 5, 3)});
  CHECK(read.refused("group 2 is damaged or missing in 00000012.wal at byte 8192"));
  const Read cut = read_images({Image(12, 5, 1).group(1, 0), Image(13, 4, 1), Image(14, 5, 3)});
  CHECK(cut.refused("group 2 is damaged or missing in 00000012.wal at byte 8192"));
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
  CHECK(read_images({Image(10, 3, 1).group(1, 0), Image(11, 4, 1).add(Bytes(1))}).refused("already used"));
  // Also behind a torn end. There, no group of the second file is read any more.
  CHECK(read_images({Image(10, 3, 1).group(1, 0).group(2, 1).damage(1), Image(11, 4, 1).group(1, 0)}).refused("already used"));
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

namespace {

// The block of group 91 in a log 00000010.wal of this database. It says that group 90 was safe.
// The real writer wrote it, at byte 12288. A user can have it in a restored or copied log file.
Bytes block_of_group_91() {
  Disk original;
  auto log = must(wal::LogWriter::create(original.fs, "db", sample_identity(), 10, 3, 89));
  for (int i = 0; i < 3; ++i) {
    REQUIRE(log.append(1, 1, 1, bytes_of("restored")).ok());
    REQUIRE_OK(log.sync());
  }
  const Bytes file = *original.fs.content("db/00000010.wal");
  return Bytes(file.begin() + 3 * kBlock, file.begin() + 4 * kBlock);
}

// Group 1 is good. Group 2 has `inner` in its payload, at byte 12288 + `shift` of the file, and its
// first block is lost. Nothing was synced, so this is a plain crash.
Read read_torn_group_with(const Bytes& inner, uint64_t shift) {
  Bytes payload(kBlock - 64 + shift);
  payload.insert(payload.end(), inner.begin(), inner.end());
  Disk disk;
  auto log = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 10, 3, 1));
  REQUIRE(log.append(1, 1, 1, bytes_of("one")).ok());
  REQUIRE(log.append(1, 2, 1, payload).ok());
  const Read whole = nothing_dropped(disk.read(10));
  CHECK(whole.numbers() == Numbers{1, 2});
  CHECK(whole.payloads[1] == payload);
  disk.fs.overwrite("db/00000010.wal", 2 * kBlock, Bytes(kBlock));
  return disk.read(10);
}

}  // namespace

TEST_CASE("a copy of a later group inside a torn payload is only data") {
  for (const uint64_t blocks : Numbers{1, 2, 7}) {
    const Read read = read_torn_group_with(block_of_group_91(), blocks * kBlock);
    REQUIRE_OK(read.status);
    CHECK(read.numbers() == Numbers{1});
    CHECK(read.report.dropped_at == 2 * kBlock);
  }
  // Known limit: a copy at exactly its old position, in a file with its old number, is a group.
  CHECK(read_torn_group_with(block_of_group_91(), 0).refused("group 91 in 00000010.wal at byte 12288"));
}

TEST_CASE("a payload that a user made up cannot look like a group") {
  // Correct magic, epoch, numbers, place and checksum. The user does not know the secret. One wrong
  // bit in it is enough, and a proof of zeros is wrong too.
  for (const int guess : {0, 1, 2}) {
    Bytes fake = raw_group({10, 3 * kBlock}, {1, 3, 91, 1, 90, 1}, bytes_of("fake"));
    wal::Identity guessed = sample_identity();
    guessed.secret = guess == 0 ? wal::Id16{} : guessed.secret;
    guessed.secret[15] ^= guess == 1 ? 0x80 : 0;
    repair_group({10, 3 * kBlock}, fake, guessed);
    if (guess == 2) {
      std::fill_n(fake.begin() + 56, 8, uint8_t{0});
      const uint32_t checksum = crc32c(ByteSpan(fake).subspan(8));
      std::memcpy(fake.data() + 4, &checksum, sizeof checksum);
    }
    const Read read = read_torn_group_with(fake, 0);
    REQUIRE_OK(read.status);
    CHECK(read.numbers() == Numbers{1});
  }
  // The same bytes with the right secret are a group, so the test can fail.
  const Bytes real = raw_group({10, 3 * kBlock}, {1, 3, 91, 1, 90, 1}, bytes_of("fake"));
  CHECK(read_torn_group_with(real, 0).refused("group 91 in 00000010.wal at byte 12288"));
}

TEST_CASE("a group that was copied to another block is not valid") {
  // Group 3 says that group 2 was safe. Group 2 is lost.
  const auto with_group_3_in = [](uint64_t to_block) {
    Disk disk;
    auto log = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 10, 3, 1));
    for (int i = 0; i < 3; ++i) {
      REQUIRE(log.append(1, 1, 1, bytes_of("group")).ok());
      REQUIRE_OK(log.sync());
    }
    const Bytes file = *disk.fs.content("db/00000010.wal");
    const Bytes group_3(file.begin() + 3 * kBlock, file.end());
    disk.fs.overwrite("db/00000010.wal", 2 * kBlock, Bytes(2 * kBlock));
    disk.fs.overwrite("db/00000010.wal", to_block * kBlock, group_3);
    return disk.read(10);
  };
  CHECK(with_group_3_in(3).refused("group 3 in 00000010.wal at byte 12288"));  // its own place
  for (const uint64_t block : Numbers{2, 4, 5}) {
    CAPTURE(block);
    const Read read = with_group_3_in(block);
    REQUIRE_OK(read.status);
    CHECK(read.numbers() == Numbers{1});
  }
}

TEST_CASE("a log file that was renamed to another number is refused with both names") {
  Disk disk;
  auto first = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 10, 3, 1));
  REQUIRE(first.append(1, 1, 1, bytes_of("one")).ok());
  REQUIRE_OK(first.sync());
  auto second = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 11, 3, 2));
  REQUIRE(second.append(1, 2, 1, bytes_of("two")).ok());
  REQUIRE_OK(second.sync());
  CHECK(nothing_dropped(disk.read(10)).numbers() == Numbers{1, 2});
  REQUIRE_OK(disk.fs.rename("db/00000011.wal", "db/00000012.wal"));
  CHECK(disk.read(10).refused("the header of 00000012.wal is wrong: it was written as 00000011.wal"));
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
