// Damaged, cut and hostile container files must be refused, and never read outside of memory.
#include <algorithm>
#include <functional>
#include <limits>

#include "store_test_files.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

const Sections kSmall = {{"first", pattern(70)}, {"empty", {}}, {"second", pattern(200, 2)}};

// Opens the bytes and, if that works, reads every section and checks the whole file.
Status open_and_read(const Bytes& bytes) {
  OneFile file(bytes);
  VW_ASSIGN(const auto reader, file.open());
  uint64_t total = 0;
  for (const std::string& name : reader.names()) {
    const uint64_t length = must(reader.length(name));
    REQUIRE(length <= bytes.size());  // or the next line would ask for any amount of memory
    total += length;
    VW_TRY(reader.read(name).status());
  }
  REQUIRE(total <= bytes.size());
  return reader.check_all();
}

// `words` must be in the message. Without it, a test could pass because some other check failed.
void expect_refused(const Bytes& bytes, const std::string& words) {
  OneFile file(bytes);
  const auto reader = file.open();
  REQUIRE_FALSE(reader.ok());
  CHECK_CODE(reader.status(), Code::kDamaged);
  CHECK_MESSAGE(reader.status().message().find(words) != std::string::npos, reader.status().message());
}

// Position of the entry of section `index` in the footer, after its name.
uint64_t entry_numbers_at(const Bytes& file, uint64_t index) {
  uint64_t at = layout_of(file).footer_at + 4;
  for (uint64_t i = 0;; ++i) {
    at += 4 + number_at<uint32_t>(file, at);
    if (i == index) return at;
    at += 16;
  }
}

}  // namespace

TEST_CASE("one flipped bit anywhere in a small file is found") {
  const Bytes good = container_bytes(kSmall);
  REQUIRE_OK(open_and_read(good));
  const Layout l = layout_of(good);
  OneFile file(good);
  for (uint64_t at = 0; at < good.size(); ++at) {
    CAPTURE(at);
    // Every bit of the used header fields, the footer and the tail; one bit of each other byte.
    const bool each_bit = at < 64 || at >= kHeader - 4;
    for (unsigned bit = each_bit ? 0 : at % 8; bit < 8; bit += each_bit ? 1 : 8) {
      const OneFlip flip(file, at * 8 + bit);
      const auto reader = file.open();
      const bool in_body = at >= kHeader && at < l.footer_at;
      if (!in_body) REQUIRE_FALSE(reader.ok());
      if (reader.ok()) {
        CHECK_CODE(reader->check_all(), Code::kDamaged);
      } else {
        CHECK_CODE(reader.status(), Code::kDamaged);
      }
    }
  }
}

TEST_CASE("check_all finds damage that happens after the file was opened") {
  const Bytes good = container_bytes(kSmall);
  OneFile file(good);
  const auto reader = must(file.open());
  for (uint64_t at = 0; at < good.size(); at += 3) {
    CAPTURE(at);
    REQUIRE(file.fs().flip_bit(file.path(), at * 8 + at % 8));
    CHECK_CODE(reader.check_all(), Code::kDamaged);
    REQUIRE(file.fs().flip_bit(file.path(), at * 8 + at % 8));
  }
  REQUIRE_OK(reader.check_all());
}

TEST_CASE("a flipped bit in a file of several chunks is found by every read that touches it") {
  const Bytes data = pattern(3 * kChunk + 5000);
  const Bytes good = container_bytes({{"head", pattern(100)}, {"data", data}, {"tail", pattern(100)}});
  std::mt19937_64 random(seed_or(11));
  const uint64_t body = layout_of(good).footer_at - kHeader;
  OneFile file(good);
  const auto reader = must(file.open());
  for (int i = 0; i < 60; ++i) {
    const uint64_t in_body = random() % body;
    CAPTURE(in_body);
    const OneFlip flip(file, (kHeader + in_body) * 8 + random() % 8);
    CHECK_CODE(reader.check_all(), Code::kDamaged);
    // A part of 1000 bytes fails exactly if it touches the damaged chunk.
    const uint64_t bad_chunk = in_body / kChunk;
    for (uint64_t at = 0; at + 1000 <= data.size(); at += 20000) {
      const uint64_t begin = 128 + at;  // "data" starts 128 bytes after the header
      const bool touches = begin / kChunk <= bad_chunk && bad_chunk <= (begin + 999) / kChunk;
      const auto part = reader.read_part("data", at, 1000);
      CHECK(part.ok() == !touches);
      if (touches) CHECK_CODE(part.status(), Code::kDamaged);
    }
  }
}

TEST_CASE("damaged bytes never reach the caller's memory") {
  const Bytes data = pattern(3 * kChunk);
  OneFile file(container_bytes({{"data", data}}));
  const auto reader = must(file.open());
  REQUIRE(file.fs().flip_bit(file.path(), (kHeader + 2 * kChunk + 5) * 8));
  Bytes mine(data.size(), 0xAA);
  CHECK_CODE(reader.read_into("data", mine), Code::kDamaged);
  CHECK(mine == Bytes(data.size(), 0));
}

TEST_CASE("read_into leaves zeros after every error, also for a missing section or a wrong size") {
  OneFile file(container_bytes({{"a", pattern(3)}}));
  const auto reader = must(file.open());
  Bytes mine(3, 0xAA);
  CHECK_CODE(reader.read_into("b", mine), Code::kDamaged);
  CHECK(mine == Bytes(3, 0));
  for (const size_t size : {2U, 4U}) {
    Bytes wrong(size, 0xAA);
    CHECK_CODE(reader.read_into("a", wrong), Code::kInvalidArgument);
    CHECK(wrong == Bytes(size, 0));
  }
  file.fs().set_unreadable(file.path(), true);
  mine.assign(3, 0xAA);
  CHECK_CODE(reader.read_into("a", mine), Code::kIoError);
  CHECK(mine == Bytes(3, 0));
}

TEST_CASE("a file cut at any length is refused") {
  const Bytes good = container_bytes(kSmall);
  for (size_t length = 0; length < good.size(); ++length) {
    CAPTURE(length);
    expect_refused(Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(length)), "not complete");
  }
  Bytes longer = good;
  longer.push_back(0);
  expect_refused(longer, "not complete");
}

TEST_CASE("a file with a wrong identity is refused with its own message") {
  OneFile file(container_bytes(kSmall));
  CHECK(file.open().ok());
  const auto refused = [&](const FileIdentity& expected, const std::string& words) {
    const auto reader = file.open(expected);
    REQUIRE_FALSE(reader.ok());
    CHECK_CODE(reader.status(), Code::kDamaged);
    CHECK_MESSAGE(reader.status().message().find(words) != std::string::npos, reader.status().message());
  };
  refused({FileKind::kSegment, id16(1), 35}, "number 34");
  refused({FileKind::kSegment, id16(2), 34}, "another database");
  refused({FileKind::kGraph, id16(1), 34}, "kind 2");
}

TEST_CASE("the helper repair makes every checksum right, and each of them is needed") {
  const Bytes good = container_bytes({{"data", pattern(2 * kChunk + 500)}, {"last", pattern(70)}});
  const Layout l = layout_of(good);
  REQUIRE(l.chunks == 3);
  // The unused part of the header, each chunk, a gap behind a section, and a name in the footer.
  const std::vector<std::pair<uint64_t, std::string>> places = {
      {1000, "the header fails its checksum"},          {kHeader, "fail their checksum"},
      {kHeader + kChunk + 5, "fail their checksum"},    {kHeader + 2 * kChunk + 505, "fail their checksum"},
      {l.footer_at + 8, "the footer fails its checksum"}};
  for (const auto& [at, words] : places) {
    CAPTURE(at);
    Bytes bad = good;
    bad[at] ^= 1U;
    const Status status = open_and_read(bad);
    CHECK_CODE(status, Code::kDamaged);
    CHECK_MESSAGE(status.message().find(words) != std::string::npos, status.message());
    repair(bad, l);
    REQUIRE(bad != good);
    REQUIRE_OK(open_and_read(bad));
  }
}

TEST_CASE("each number of the header has its own check, also when the checksum is right") {
  const Bytes good = container_bytes(kSmall);
  const Layout l = layout_of(good);
  const auto patched = [&](uint64_t at, uint32_t value) {
    Bytes bad = good;
    put_at(bad, at, value);
    repair(bad, l);
    return bad;
  };
  expect_refused(patched(0, 7), "not a vecwell file");
  expect_refused(patched(8, 2), "format version 2 is newer");
  expect_refused(patched(8, 0xFFFFFFFF), "is newer");
  expect_refused(patched(8, 0), "format version 0");
  for (unsigned bit = 0; bit < 32; ++bit) expect_refused(patched(12, 1U << bit), "reader flags");
  expect_refused(patched(20, 99), "kind 99");
  expect_refused(patched(24, 7), "another database");
  expect_refused(patched(40, 35), "number 35");
  expect_refused(patched(44, 1), "number");
  expect_refused(patched(48, 1), "encrypted");
  REQUIRE_OK(open_and_read(patched(16, 5)));  // an unknown writer flag does not stop a reader
}

TEST_CASE("hostile numbers in the tail are refused") {
  const Bytes good = container_bytes(kSmall);
  const Layout l = layout_of(good);
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  for (const uint64_t value : {uint64_t{0}, l.footer_at - 64, l.footer_at + 1, l.footer_at + 64, l.tail_at, uint64_t{good.size()}, max, max - 63,
                               uint64_t{1} << 63}) {
    CAPTURE(value);
    Bytes bad = good;
    put_at(bad, l.tail_at, value);
    expect_refused(bad, "does not end where the tail starts");
    // The length that makes the sum right again, with a right checksum if the bytes exist.
    const uint64_t length = l.tail_at - value;
    put_at(bad, l.tail_at + 8, length);
    if (value <= l.tail_at) put_at(bad, l.tail_at + 16, crc32c(ByteSpan(bad).subspan(value, length)));
    const bool possible = value >= kHeader && value % 64 == 0;  // then other bytes are read as the footer
    expect_refused(bad, value > l.tail_at ? "does not end where" : possible ? "too many sections" : "starts at a wrong position");
  }
  for (const uint64_t value : {uint64_t{0}, l.footer_length - 1, l.footer_length + 1, max, max - l.footer_at + 1}) {
    CAPTURE(value);
    Bytes bad = good;
    put_at(bad, l.tail_at + 8, value);
    expect_refused(bad, "does not end where the tail starts");
  }
}

TEST_CASE("hostile numbers in the footer are refused, also when every checksum is right") {
  const Bytes good = container_bytes(kSmall);
  const Layout l = layout_of(good);
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  const auto refused = [&](const std::string& words, const std::function<void(Bytes&)>& change) {
    Bytes bad = good;
    change(bad);
    repair(bad, l);
    expect_refused(bad, words);
  };
  const std::vector<std::pair<uint32_t, std::string>> counts = {{0, "longer than its sections"},
                                                                 {2, "longer than its sections"},
                                                                 {4, "section list in the footer is broken"},
                                                                 {4097, "too many sections"},
                                                                 {0xFFFFFFFF, "too many sections"}};
  for (const auto& [count, words] : counts) {
    CAPTURE(count);
    refused(words, [&, number = count](Bytes& b) { put_at(b, l.footer_at, number); });
  }
  for (const uint32_t length : {0U, 129U, 0xFFFFFFFFU}) {
    CAPTURE(length);
    refused("section list in the footer is broken", [&](Bytes& b) { put_at(b, l.footer_at + 4, length); });
  }
  for (const uint32_t length : {4U, 6U}) {  // the numbers behind the name then start at a wrong byte
    refused("section 0 is not inside", [&](Bytes& b) { put_at(b, l.footer_at + 4, length); });
  }
  for (uint64_t section = 0; section < 3; ++section) {
    CAPTURE(section);
    const uint64_t at = entry_numbers_at(good, section);
    const auto offset = number_at<uint64_t>(good, at);
    const auto length = number_at<uint64_t>(good, at + 8);
    const std::string words = "section " + std::to_string(section) + " is not inside of the body, behind the section before it";
    for (const uint64_t value : {uint64_t{0}, offset + 1, offset - 64, offset + 64, l.footer_at + 64, l.tail_at, max, max - 63, max - length + 1}) {
      CAPTURE(value);
      refused(words, [&](Bytes& b) { put_at(b, at, value); });
    }
    if (section < 2) {  // the longer section ends inside of the body, and the next one is then too early
      refused("section " + std::to_string(section + 1) + " is not inside", [&](Bytes& b) { put_at(b, at + 8, length + 64); });
    } else {
      refused(words, [&](Bytes& b) { put_at(b, at + 8, length + 64); });
    }
    for (const uint64_t value : {l.footer_at - offset + 1, max, max - offset, max - offset + 1, uint64_t{1} << 40}) {
      CAPTURE(value);
      refused(words, [&](Bytes& b) { put_at(b, at + 8, value); });
    }
  }
  // "first" and "empty" have five letters, so one name can be written over the other.
  refused("two sections with one name", [&](Bytes& b) {
    std::copy_n(b.begin() + static_cast<std::ptrdiff_t>(l.footer_at + 8), 5,
                b.begin() + static_cast<std::ptrdiff_t>(entry_numbers_at(good, 1) - 5));
  });
}

TEST_CASE("random changes with right checksums never crash the reader") {
  const Bytes good = container_bytes(kSmall);
  const Layout l = layout_of(good);
  const uint64_t seed = seed_or(5);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  uint64_t opened = 0;
  uint64_t refused = 0;
  for (uint64_t run = 0; run < seeds(3000); ++run) {
    CAPTURE(run);
    Bytes bad = good;
    for (uint64_t changes = 1 + random() % 4; changes > 0; --changes) {
      // Mostly in the footer, where the numbers are.
      const uint64_t at = random() % 8 == 0 ? random() % bad.size() : l.footer_at + random() % (bad.size() - l.footer_at);
      bad[at] = random() % 2 == 0 ? static_cast<uint8_t>(random()) : static_cast<uint8_t>(random() % 2 * 0xFF);
    }
    repair(bad, l);
    if (bad == good) continue;  // the same bytes again, or a checksum that repair put back
    const Status status = open_and_read(bad);
    if (!status.ok()) check_refused_by_a_rule(status);
    ++(status.ok() ? opened : refused);
  }
  CHECK(opened > seeds(3000) / 30);  // a changed name or a changed byte of the body is valid content
  CHECK(refused > seeds(3000) / 3);
}
