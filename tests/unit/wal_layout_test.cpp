// The exact bytes of a log, and names of log files.
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;
using wal::LogWriter;

TEST_CASE("log names have 8 digits or more, and each number has one spelling") {
  CHECK(wal::log_name(12) == "00000012.wal");
  CHECK(wal::log_name(123456789) == "123456789.wal");
  for (const uint64_t number : {uint64_t{1}, uint64_t{99999999}, uint64_t{100000000}, UINT64_MAX}) {
    CHECK(wal::log_number(wal::log_name(number)) == number);
  }
  for (const char* name : {"", ".wal", "12.wal", "000000012.wal", "00000000.wal", "00000012.seg", "00000012.wal.tmp",
                           "0000001x.wal", "+0000012.wal", "-0000012.wal", "99999999999999999999.wal", "MANIFEST"}) {
    CAPTURE(name);
    CHECK(wal::log_number(name) == 0);
  }
}

TEST_CASE("the writer produces exactly the bytes of the format table") {
  Disk disk;
  auto log = must(LogWriter::create(disk.fs, "db", sample_identity(), 12, 7, 41));
  const Bytes first = pattern(5000, 1);
  CHECK(must(log.append(3, 900, 1234, first)) == 41);
  REQUIRE_OK(log.sync());
  const Bytes second = pattern(100, 2);
  CHECK(must(log.append(1, 903, 1235, second)) == 42);
  REQUIRE_OK(log.seal(904, 1236));

  Bytes expected = raw_header(12, 7, 41);
  const auto add = [&](const wal::GroupHeader& header, const Bytes& payload) {
    const Bytes bytes = raw_group({12, expected.size()}, header, payload);
    expected.insert(expected.end(), bytes.begin(), bytes.end());
    expected.resize((expected.size() + 4095) / 4096 * 4096);
  };
  add({3, 7, 41, 900, 40, 1234}, first);
  add({1, 7, 42, 903, 41, 1235}, second);
  add({0, 7, 43, 904, 42, 1236}, {});
  CHECK(disk.fs.content("db/00000012.wal") == expected);
  CHECK(log.size() == expected.size());
}

TEST_CASE("the format table has the positions that the test helper writes") {
  // Fixed positions, checked without any helper that counts bytes.
  const Bytes header = raw_header(0x1122, 0x3344, 0x5566);
  CHECK(as_text(ByteSpan(header).first(8)) == "vecwellL");
  CHECK(header[8] == 1);
  CHECK(header[24] == 1);  // database id
  CHECK(header[40] == 0x22);
  CHECK(header[48] == 0x44);
  CHECK(header[56] == 0x66);
  CHECK(header[64] == 200);  // secret
  CHECK(header[79] == 185);
  CHECK(header[80] == 0);
  const Bytes group = raw_group({12, 4096}, {0x0A0B, 0x1C1D, 0x2E2F, 0x3031, 0x4243, 0x5455}, bytes_of("xyz"));
  CHECK(group.size() == 67);
  CHECK(as_text(ByteSpan(group).first(4)) == "vwlg");
  CHECK(group[8] == 3);
  CHECK(group[12] == 0x0B);
  CHECK(group[16] == 0x1D);
  CHECK(group[24] == 0x2F);
  CHECK(group[32] == 0x31);
  CHECK(group[40] == 0x43);
  CHECK(group[48] == 0x55);
  CHECK(group[64] == 'x');
}

TEST_CASE("the proof and the checksum of a group are the ones that another program computed") {
  // From SipHash-2-4 and a bit by bit CRC32C in Python. The proof: bytes 8 to 55, file number 12,
  // position 4096. The checksum: bytes 8 to 66.
  Disk disk;
  auto log = must(LogWriter::create(disk.fs, "db", sample_identity(), 12, 7, 41));
  REQUIRE(log.append(3, 900, 1234, bytes_of("xyz")).ok());
  const Bytes file = *disk.fs.content("db/00000012.wal");
  uint32_t checksum = 0;
  std::memcpy(&checksum, file.data() + 4096 + 4, sizeof checksum);
  CHECK(checksum == 0x915AFBCDU);
  uint64_t proof = 0;
  std::memcpy(&proof, file.data() + 4096 + 56, sizeof proof);
  CHECK(proof == 0x00C4125BC8A90904U);
}
