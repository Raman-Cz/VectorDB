// The search for groups behind damaged bytes: it must find the same groups as a slow, simple
// search, and its cost must not depend on what the blocks contain. Also: read errors.
#include "wal/layout.h"
#include "wal/scan.h"
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint64_t kScanned = 10;  // the number of the file in the tests of the search

// A disk that counts the bytes that were read and fails reads behind a position in one file.
class WatchedFs final : public Fs {
 public:
  explicit WatchedFs(Fs& below) : below_(below) {}
  uint64_t bytes_read = 0;
  uint64_t largest_read = 0;
  std::string failing_path;
  uint64_t fails_from = UINT64_MAX;  // a read that touches this position or a later one fails
  bool short_reads = false;          // give fewer bytes instead of an error

  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    VW_ASSIGN(auto file, below_.open_read(path));
    return std::unique_ptr<File>(std::make_unique<WatchedFile>(*this, std::move(file), path));
  }
  Result<std::vector<std::string>> list(const std::string& folder) override { return below_.list(folder); }
  Result<std::unique_ptr<File>> create(const std::string&) override { return unexpected(); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string&) override { return unexpected(); }
  Status rename(const std::string&, const std::string&) override { return unexpected(); }
  Status remove(const std::string&) override { return unexpected(); }
  Status create_folder(const std::string&) override { return unexpected(); }
  Status sync_folder(const std::string&) override { return unexpected(); }
  Result<uint64_t> free_space(const std::string&) override { return unexpected(); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string&, const std::string&) override { return unexpected(); }

 private:
  static Status unexpected() { return {Code::kInternal, "a reader must not call this"}; }
  class WatchedFile final : public File {
   public:
    WatchedFile(WatchedFs& fs, std::unique_ptr<File> below, std::string path)
        : fs_(fs), below_(std::move(below)), path_(std::move(path)) {}
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
      if (path_ == fs_.failing_path && offset + out.size() > fs_.fails_from) {
        if (!fs_.short_reads) return Status(Code::kIoError, "bad sector");
        return below_->read_at(offset, out.first(fs_.fails_from > offset ? fs_.fails_from - offset : 0));
      }
      fs_.bytes_read += out.size();
      fs_.largest_read = std::max<uint64_t>(fs_.largest_read, out.size());
      return below_->read_at(offset, out);
    }
    Status write_at(uint64_t, ByteSpan) override { return unexpected(); }
    Status sync(SyncKind) override { return unexpected(); }
    Result<uint64_t> size() override { return below_->size(); }

   private:
    WatchedFs& fs_;
    std::unique_ptr<File> below_;
    std::string path_;
  };
  Fs& below_;
};

// The simple search: test each block by itself.
std::vector<uint64_t> simple_scan(const Bytes& file, uint64_t from) {
  std::vector<uint64_t> found;
  for (uint64_t at = from; at + 64 <= file.size(); at += kBlock) {
    const ByteSpan rest = ByteSpan(file).subspan(at);
    uint32_t length = 0;
    uint32_t stored = 0;
    std::memcpy(&length, rest.data() + 8, sizeof length);
    std::memcpy(&stored, rest.data() + 4, sizeof stored);
    if (as_text(rest.first(4)) != "vwlg" || length > rest.size() - 64) continue;
    if (raw_checksum({kScanned, at}, rest.subspan(8, 56 + length)) == stored) found.push_back(at);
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
      const Bytes group = raw_group(image.next(), {1, 3, i, i, i - 1, 1}, payload);
      if (group.size() < 20000) earlier.push_back(group);
      image.add(group);
      if (pick(3) == 0) image.damage(i - 1);
    }
    Bytes bytes = image.bytes();
    bytes.resize(bytes.size() - pick(3 * kBlock));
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
  // Every block says: I am a group with 8 MiB. Testing each claim by itself would read 16 GiB.
  Image image(10, 3, 1);
  image.group(1, 0);
  Bytes bytes = image.bytes();
  const uint64_t blocks = 4096;
  Bytes claim = raw_group({10, 2 * kBlock}, {1, 3, 9, 9, 8, 1}, {});
  const uint32_t length = 8U << 20;
  std::memcpy(claim.data() + 8, &length, sizeof length);
  const uint64_t start = bytes.size();
  bytes.resize(start + blocks * kBlock);
  for (uint64_t i = 0; i < blocks; ++i) {
    std::ranges::copy(claim, bytes.begin() + static_cast<std::ptrdiff_t>(start + i * kBlock));
  }
  Disk disk;
  disk.put("00000010.wal", bytes);
  WatchedFs fs(disk.fs);
  const Read read = read_folder(fs, 10, 1, 0);
  REQUIRE_OK(read.status);
  CHECK(read.numbers() == Numbers{1});
  CHECK(fs.bytes_read < 2 * bytes.size());  // once for the search, and the first claim once more
}

TEST_CASE("a stored length is never used before it was compared with the limit and the file") {
  for (const uint64_t length : {uint64_t{UINT32_MAX}, wal::kMaxPayload + 1, wal::kMaxPayload, uint64_t{8192}}) {
    CAPTURE(length);
    Bytes claim = raw_group({10, 2 * kBlock}, {1, 3, 2, 9, 1, 1}, {});
    std::memcpy(claim.data() + 8, &length, 4);
    Disk disk;
    disk.put(Image(10, 3, 1).group(1, 0).add(claim));
    WatchedFs fs(disk.fs);
    const Read read = read_folder(fs, 10, 1, 0);
    REQUIRE_OK(read.status);
    CHECK(read.numbers() == Numbers{1});
    CHECK(fs.largest_read <= 3 * kBlock);  // the whole file
  }
}

TEST_CASE("a read error is an error at every position, and never the end of the log") {
  const std::vector<Image> images{Image(10, 3, 1).group(1, 0).group(2, 1), Image(11, 3, 3).group(3, 2).group(4, 2).damage(1).group(5, 2)};
  Disk disk;
  for (const Image& image : images) disk.put(image);
  REQUIRE_OK(disk.read(10).status);
  for (const Image& image : images) {
    for (const bool short_reads : {false, true}) {
      for (uint64_t at = 0; at < image.bytes().size(); at += kBlock / 2) {
        CAPTURE(at);
        WatchedFs fs(disk.fs);
        fs.failing_path = "db/" + wal::log_name(image.number());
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

TEST_CASE("a read error in a large log is found although the groups before it are good") {
  Image image(10, 3, 1);
  for (uint64_t i = 1; i <= 40; ++i) image.group(i, i - 1, pattern(100'000, i));
  Disk disk;
  disk.put(image);
  WatchedFs fs(disk.fs);
  fs.failing_path = "db/00000010.wal";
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
