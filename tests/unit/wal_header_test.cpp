// The header of a log at open: rule 2 of "Reading at open". What a crash can leave behind is ignored.
// Everything else is refused.
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;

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
  wal::Identity other_secret = sample_identity();
  other_secret.secret[5] ^= 1;
  return {{"it was written as 00000009.wal", raw_header(9, 3, 1)},
          {"it was written as 00000012.wal", raw_header(12, 3, 2)},
          {"it belongs to another database", raw_header(11, 3, 2, other)},
          {"it belongs to another database", raw_header(9, 3, 2, other)},
          {"it has the secret of another database", raw_header(11, 3, 2, other_secret)}};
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

TEST_CASE("a header that this program cannot read is refused behind a torn end too") {
  Disk disk;
  disk.put(Image(10, 3, 1).group(1, 0).group(2, 1).damage(1));
  Bytes newer = Image(11, 4, 2).bytes();
  newer[8] = 2;
  repair_header(newer);
  disk.put("00000011.wal", newer);
  CHECK(disk.read(10).refused("00000011.wal is not readable: it has format version 2"));
}
