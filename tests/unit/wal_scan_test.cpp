// The search for groups behind damaged bytes: it must find the same groups as a slow, simple
// search, and its cost must not depend on what the blocks contain. Also: read errors.
#include <algorithm>

#include "wal/layout.h"
#include "wal/scan.h"
#include "wal_test_watched_fs.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint64_t kScanned = 10;  // the number of the file in the tests of the search

// The simple search: test each block by itself.
std::vector<uint64_t> simple_scan(const Bytes& file, uint64_t from) {
  std::vector<uint64_t> found;
  for (uint64_t at = from; at + 64 <= file.size(); at += kBlock) {
    const ByteSpan rest = ByteSpan(file).subspan(at);
    uint32_t length = 0;
    std::memcpy(&length, rest.data() + 8, sizeof length);
    if (as_text(rest.first(4)) != "vwlg" || length > rest.size() - 64) continue;
    Bytes repaired(rest.begin(), rest.begin() + 64 + length);
    repair_group({kScanned, at}, repaired);
    if (std::ranges::equal(repaired, rest.first(64 + length))) found.push_back(at);
  }
  return found;
}

std::vector<uint64_t> fast_scan(const Bytes& bytes, uint64_t from, uint64_t number = kScanned) {
  Disk disk;
  disk.put("f", bytes);
  auto file = must(disk.fs.open_read("db/f"));
  std::vector<uint64_t> found;
  const auto end = wal::scan_groups(*file, number, sample_identity(), from, bytes.size(), [&](const wal::FoundGroup& group) {
    found.push_back(group.at);
    return Status();
  });
  REQUIRE_OK(end.status());
  uint64_t used = bytes.size();
  while (used > from && bytes[used - 1] == 0) --used;
  CHECK(end.value() == used);
  std::ranges::sort(found);
  return found;
}

}  // namespace

TEST_CASE("skipping zeros in the checksum gives the same as adding zeros") {
  // Up to the largest group: 65 MiB and the 56 bytes of the header that the checksum covers.
  const Bytes zeros(wal::kMaxPayload + 56);
  for (const uint64_t count : Numbers{(1U << 22) - 1, (1U << 22) + 5, (1U << 26) - 1, (1U << 26) + 3, zeros.size()}) {
    CAPTURE(count);
    CHECK(wal::skip_zeros(0x12345678U, count) == ~crc32c(ByteSpan(zeros).first(count), ~0x12345678U));
  }
  for (const uint64_t count : Numbers{0, 1, 2, 3, 63, 64, 1000, 4096, 100001}) {
    for (const uint32_t state : {0U, 1U, 0xFFFFFFFFU, 0x12345678U}) {
      CHECK(wal::skip_zeros(state, count) == ~crc32c_portable(Bytes(count), ~state));
    }
  }
}

TEST_CASE("the search finds the same groups as a simple search, in random files") {
  const uint64_t base = seed_or(1);
  size_t groups = 0;
  size_t moved = 0;
  for (uint64_t seed = base; seed < base + 15; ++seed) {
    CAPTURE(seed);
    std::mt19937_64 random(seed);
    const auto pick = [&](uint64_t bound) { return random() % bound; };
    Image image(kScanned, 3, 1);
    std::vector<Bytes> earlier;
    for (uint64_t i = 1; image.bytes().size() < 2'500'000; ++i) {
      // Some payloads are full of groups on block boundaries. The test knows the secret, so a part
      // of them is valid at this place. The others are copies from another place.
      const uint64_t payload_at = image.next().at + 64;
      Bytes payload(pick(3) == 0 ? pick(700'000) : pick(9000));
      for (uint64_t at = kBlock - 64; at + kBlock < payload.size(); at += kBlock * (1 + pick(3))) {
        if (earlier.empty()) break;
        Bytes copy = earlier[pick(earlier.size())];
        if (pick(2) == 0) {
          copy = raw_group({kScanned, payload_at + at}, {1, 3, i, i, i, 1}, ByteSpan(copy).subspan(64));
        } else {
          ++moved;
        }
        std::copy_n(copy.begin(), std::min<uint64_t>(copy.size(), payload.size() - at),
                    payload.begin() + static_cast<std::ptrdiff_t>(at));
      }
      if (pick(4) == 0) payload.resize((payload.size() / kBlock + 1) * kBlock - 64);  // fills its last block
      const Bytes group = raw_group(image.next(), {1, 3, i, i, i - 1, 1}, payload);
      if (group.size() < 20000) earlier.push_back(group);
      image.add(group);
      if (pick(3) == 0) image.damage(i - 1);
    }
    Bytes bytes = image.bytes();
    if (pick(2) == 0) bytes.resize(bytes.size() - pick(3 * kBlock));
    const uint64_t from = pick(20) * kBlock;
    const std::vector<uint64_t> found = simple_scan(bytes, from);
    CHECK(fast_scan(bytes, from) == found);
    groups += found.size();
  }
  // Over all files, because one file can consist of a few huge groups.
  CHECK(groups > 1000);
  CHECK(moved > 1000);
}

TEST_CASE("the search finds a group only in the file that it was written for") {
  const Bytes bytes = Image(kScanned, 3, 1).group(1, 0).group(2, 1).group(3, 2).bytes();
  CHECK(fast_scan(bytes, kBlock) == Numbers{kBlock, 2 * kBlock, 3 * kBlock});
  CHECK(fast_scan(bytes, kBlock, kScanned + 1).empty());
}

TEST_CASE("a log full of blocks that claim to be huge groups is read a fixed number of times") {
  // Every block says: I am a group with 8 MiB, with a correct proof. Only somebody who knows the
  // secret can write this. Testing each claim by itself would read 16 GiB.
  Image image(10, 3, 1);
  image.group(1, 0);
  Bytes bytes = image.bytes();
  const uint64_t blocks = 4096;
  const uint64_t start = bytes.size();
  bytes.resize(start + blocks * kBlock);
  for (uint64_t i = 0; i < blocks; ++i) {
    const uint64_t at = start + i * kBlock;
    std::ranges::copy(raw_claim({10, at}, 8U << 20), bytes.begin() + static_cast<std::ptrdiff_t>(at));
  }
  Disk disk;
  disk.put("00000010.wal", bytes);
  WatchedFs fs(disk.fs);
  const Read read = read_folder(fs, 10, 1, 0);
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{1});
  CHECK(fs.bytes_read < 2 * bytes.size());  // once for the search, and the first claim once more
}

TEST_CASE("a claim without a correct proof is rejected before its payload is read") {
  // A client can store such blocks. Each one claims 8 MiB, and the proof belongs to another place.
  Bytes bytes = Image(10, 3, 1).group(1, 0).bytes();
  const uint64_t start = bytes.size();
  bytes.resize(start + 4096 * kBlock);
  const Bytes claim = raw_claim({10, 7 * kBlock + 64}, 8U << 20);
  for (uint64_t at = start; at < bytes.size(); at += kBlock) std::ranges::copy(claim, bytes.begin() + static_cast<std::ptrdiff_t>(at));
  Disk disk;
  disk.put("00000010.wal", bytes);
  WatchedFs fs(disk.fs);
  const Read read = read_folder(fs, 10, 1, 0);
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{1});
  CHECK(fs.largest_read <= (1U << 20));  // the size of the read buffer
}

TEST_CASE("a group above the largest size is not a group, also if the file is long enough and all checks fit") {
  for (const uint64_t more : Numbers{0, 1}) {
    const uint64_t length = wal::kMaxPayload + more;
    Bytes bytes = raw_header(10, 3, 1);
    Bytes group = raw_claim({10, kBlock}, static_cast<uint32_t>(length));
    group[24] = 1;  // the group number, which the claim has as 9
    repair_group({10, kBlock}, group);
    group.resize(64 + length);
    const uint32_t checksum = crc32c(ByteSpan(group).subspan(8));
    std::memcpy(group.data() + 4, &checksum, sizeof checksum);
    bytes.insert(bytes.end(), group.begin(), group.end());
    bytes.resize(bytes.size() + 2 * kBlock);
    Disk disk;
    disk.put("00000010.wal", bytes);
    const Read read = disk.read(10);
    REQUIRE_OK(read.status);
    CHECK(read.headers.size() == 1 - more);
    CHECK(fast_scan(bytes, kBlock).size() == 1 - more);
  }
}

TEST_CASE("a stored length is never used before it was compared with the limit and the file") {
  for (const uint32_t length : {UINT32_MAX, static_cast<uint32_t>(wal::kMaxPayload) + 1, static_cast<uint32_t>(wal::kMaxPayload), 8192U}) {
    CAPTURE(length);
    Disk disk;
    disk.put(Image(10, 3, 1).group(1, 0).add(raw_claim({10, 2 * kBlock}, length)));
    WatchedFs fs(disk.fs);
    const Read read = read_folder(fs, 10, 1, 0);
    REQUIRE_OK(read.status);
    CHECK(read.numbers() == Numbers{1});
    CHECK(fs.largest_read <= 3 * kBlock);  // the whole file
  }
}

TEST_CASE("a read error is an error at every position, and never the end of the log") {
  // 11 has the torn end, so 11 and 12 are searched for proofs. 13 has a wrong header.
  const std::vector<Image> images{Image(10, 3, 1).group(1, 0).group(2, 1), Image(11, 3, 3).group(3, 2).group(4, 2).damage(1).group(5, 2),
                                  Image(12, 4, 4).group(4, 3).group(5, 3), Image(13, 5, 4).damage_header()};
  Disk disk;
  for (const Image& image : images) disk.put(image);
  REQUIRE_OK(disk.read(10).status);
  for (const Image& image : images) {
    for (const bool short_reads : {false, true}) {
      for (uint64_t at = 0; at < image.bytes().size(); at += kBlock / 2) {
        CAPTURE(at);
        WatchedFs fs(disk.fs);
        fs.path = "db/" + wal::log_name(image.number());
        fs.fails_from = at;
        fs.short_reads = short_reads;
        const Read read = read_folder(fs, 10, 1, 0);
        CHECK_CODE(read.status, Code::kIoError);
        CHECK(read.status.message().starts_with("read " + wal::log_name(image.number()) + " at byte "));
        const std::string cause = short_reads ? "although the file is long enough" : "bad sector";
        CHECK(read.status.message().find(cause) != std::string::npos);
      }
    }
  }
}

TEST_CASE("a file whose size is unknown, or that cannot be opened, is an error and not an empty log") {
  Disk disk;
  for (const Image& image : {Image(10, 3, 1).group(1, 0).group(2, 1).damage(1), Image(11, 4, 2).group(2, 1), Image(12, 5, 2).damage_header()}) {
    disk.put(image);
  }
  REQUIRE_OK(disk.read(10).status);
  for (const uint64_t number : Numbers{10, 11, 12}) {
    CAPTURE(number);
    WatchedFs fs(disk.fs);
    fs.path = "db/" + wal::log_name(number);
    fs.no_size = true;
    const Read no_size = read_folder(fs, 10, 1, 0);
    CHECK_CODE(no_size.status, Code::kIoError);
    CHECK(no_size.status.message() == "size of " + wal::log_name(number) + ": bad inode");
    fs.no_size = false;
    fs.gone = true;
    const Read gone = read_folder(fs, 10, 1, 0);
    CHECK_CODE(gone.status, Code::kIoError);
    CHECK(gone.status.message().starts_with("open " + wal::log_name(number)));
  }
}

TEST_CASE("a read error in a large log is found although the groups before it are good") {
  Image image(10, 3, 1);
  for (uint64_t i = 1; i <= 40; ++i) image.group(i, i - 1, pattern(100'000, i));
  Disk disk;
  disk.put(image);
  WatchedFs fs(disk.fs);
  fs.path = "db/00000010.wal";
  fs.fails_from = 3'000'000;
  const Read read = read_folder(fs, 10, 1, 0);
  CHECK_CODE(read.status, Code::kIoError);
  CHECK(read.headers.size() > 10);
}

TEST_CASE("a missing folder and an unreadable file are io errors") {
  Disk disk;
  disk.put(Image(10, 3, 1).group(1, 0));
  CHECK_CODE(read_folder(disk.fs, 10, 1, 0, "other").status, Code::kIoError);
  disk.fs.set_unreadable("db/00000010.wal", true);
  CHECK_CODE(disk.read(10).status, Code::kIoError);
}
