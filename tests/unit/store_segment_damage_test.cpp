// Damaged and hostile segment files. A hostile file has correct checksums and wrong numbers.
#include <limits>

#include "store_test_segments.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

// `words` must be in the message. Without it, a test could pass because some other check failed.
void expect_refused(const Bytes& bytes, const std::string& words) {
  OneFile disk(bytes);
  const auto reader = open_sample(disk.fs());
  REQUIRE_FALSE(reader.ok());
  CHECK_CODE(reader.status(), Code::kDamaged);
  CHECK_MESSAGE(reader.status().message().find(words) != std::string::npos, reader.status().message());
}

// Touches everything that a caller can reach, so that the memory checker sees each access.
void use_everything(const SegmentReader& reader) {
  uint64_t sum = 0;
  for (uint32_t row = 0; row < reader.row_count(); ++row) {
    REQUIRE(reader.find(reader.id(row)) == row);
    for (const char c : reader.id(row)) sum += static_cast<uint8_t>(c);
    for (const uint8_t byte : reader.metadata(row)) sum += byte;
    for (const uint32_t field : reader.text_fields()) {
      const auto text = reader.text(field, row);
      if (text.ok() && text->has_value()) sum += text.value()->size();
    }
  }
  for (uint32_t field = 0; field < 20; ++field) {
    const VectorColumn* column = reader.vectors(field);
    if (column == nullptr) continue;
    const uint64_t vectors = column->rows.empty() ? reader.row_count() : column->rows.size();
    REQUIRE(column->data.size() == vectors * column->dim);
    for (uint32_t row = 0; row < reader.row_count(); ++row) {
      const auto slot = reader.slot_of(*column, row);
      if (slot.has_value()) REQUIRE(*slot < vectors);
    }
  }
  static_cast<void>(reader.find("no such id"));
  static_cast<void>(reader.memory_bytes());
  static_cast<void>(sum);
}

template <class T>
std::function<void(Bytes&)> put(uint64_t index, T value) {
  return [=](Bytes& bytes) { put_at(bytes, index * sizeof(T), value); };
}

const std::vector<std::string> kNumberSections = {"rows", "ids.starts", "ids.table", "metadata.starts", "text.2.starts", "text.2.present",
                                                  "text.9.starts", "text.9.present", "vectors.1.rows", "vectors.4.rows"};

}  // namespace

TEST_CASE("one flipped bit in a segment is never a wrong answer") {
  const SegmentContent content = sample_content(4);
  const Bytes good = segment_bytes(content);
  for (uint64_t at = 0; at < good.size(); ++at) {
    CAPTURE(at);
    Bytes bad = good;
    bad[at] = static_cast<uint8_t>(bad[at] ^ (1U << (at % 8)));
    OneFile disk(bad);
    const auto reader = open_sample(disk.fs());
    if (!reader.ok()) {
      CHECK_CODE(reader.status(), Code::kDamaged);
      continue;
    }
    // Only the text bodies and the index bytes are read later.
    CHECK_CODE(reader.value()->check_all(), Code::kDamaged);
    CHECK_CODE(reader.value()->text(2, 0).status(), Code::kDamaged);
  }
}

TEST_CASE("a segment cut at any length is refused") {
  const Bytes good = segment_bytes(sample_content(4));
  for (size_t length = 0; length < good.size(); length += 7) {
    CAPTURE(length);
    expect_refused(Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(length)), "not complete");
  }
}

TEST_CASE("a segment of another number, database or key is refused") {
  OneFile disk(segment_bytes(sample_content(4)));
  CHECK_CODE(SegmentReader::open(disk.fs(), "db", id16(2), 34, kKey).status(), Code::kDamaged);
  REQUIRE_OK(disk.fs().rename("db/00000034.seg", "db/00000035.seg"));
  CHECK_CODE(SegmentReader::open(disk.fs(), "db", id16(1), 35, kKey).status(), Code::kDamaged);
  REQUIRE_OK(disk.fs().rename("db/00000035.seg", "db/00000034.seg"));
  HashKey other = kKey;
  other[0] ^= 1;
  CHECK_CODE(open_sample(disk.fs(), other).status(), Code::kDamaged);
  REQUIRE_OK(open_sample(disk.fs()).status());
}

TEST_CASE("the search for an id ends although a hostile file fills every place") {
  const Watchdog watchdog(20);
  const SegmentContent content = sample_content(5);
  const Bytes bad = with_section(segment_bytes(content), "ids.table", [](Bytes& bytes) {
    std::vector<uint32_t> places(bytes.size() / 4);
    std::memcpy(places.data(), bytes.data(), bytes.size());
    for (uint32_t& place : places) {
      if (place == 0) place = 1;  // every row is still found, but no place is empty
    }
    std::memcpy(bytes.data(), places.data(), bytes.size());
  });
  OneFile disk(bad);
  const auto reader = open_sample(disk.fs());
  REQUIRE_OK(reader.status());
  for (int i = 0; i < 100; ++i) CHECK_FALSE(reader.value()->find("missing " + std::to_string(i)).has_value());
  use_everything(*reader.value());
}

TEST_CASE("every number of a segment can be replaced by any other without a crash") {
  const Bytes good = segment_bytes(sample_content(5));
  int refused = 0;
  int opened = 0;
  for (const std::string& name : kNumberSections) {
    CAPTURE(name);
    size_t size = 0;
    with_section(good, name, [&](Bytes& bytes) { size = bytes.size(); });
    for (size_t at = 0; at < size; at += 4) {
      CAPTURE(at);
      for (const uint32_t value : {0U, 1U, 2U, 4U, 5U, 6U, 7U, 100U, 0x7FFFFFFFU, 0x80000000U, 0xFFFFFFFEU, 0xFFFFFFFFU}) {
        CAPTURE(value);
        const Bytes bad = with_section(good, name, [&](Bytes& bytes) {
          bytes.resize((bytes.size() + 3) / 4 * 4);  // room for the last number of a bit list
          put_at(bytes, at, value);
          if (name.ends_with("present")) bytes.resize(size);
        });
        OneFile disk(bad);
        const auto reader = open_sample(disk.fs());
        ++(reader.ok() ? opened : refused);
        if (reader.ok()) {
          use_everything(*reader.value());
        } else {
          CHECK_CODE(reader.status(), Code::kDamaged);
        }
      }
    }
  }
  CHECK(refused > 200);
  CHECK(opened > 10);  // for example the value that was already there
}

TEST_CASE("a section that is too short, too long or missing is refused") {
  const Bytes good = segment_bytes(sample_content(5));
  OneFile disk(good);
  for (const std::string& name : must(disk.open()).names()) {
    if (name.starts_with("extra.")) continue;
    CAPTURE(name);
    const std::string words = name == "rows" ? "rows and fields" : name.ends_with(".bytes") ? "points outside" : "section " + name;
    expect_refused(with_section(good, name, [](Bytes& bytes) { bytes.push_back(0); }), words);
    if (name != "text.9.bytes" && name != "vectors.1.rows") {  // these two are empty
      expect_refused(with_section(good, name, [](Bytes& bytes) { bytes.pop_back(); }), words);
      // Without its rows, field 4 claims a vector for every row, and its data is then too short.
      const std::string empty_words = name == "vectors.4.rows" ? "section vectors.4.data" : words;
      expect_refused(with_section(good, name, [](Bytes& bytes) { bytes.clear(); }), empty_words);
    }
    Sections others;
    const auto reader = must(disk.open());
    for (const std::string& other : reader.names()) {
      if (other != name) others.emplace_back(other, must(reader.read(other)));
    }
    expect_refused(container_bytes(others), "the section " + name + " is missing");
  }
}

TEST_CASE("wrong numbers with right checksums are refused") {
  const Bytes good = segment_bytes(sample_content(5));  // 5 rows, 16 places in the id table
  const auto refused = [&](const std::string& name, const std::string& words, const std::function<void(Bytes&)>& change) {
    CAPTURE(name);
    expect_refused(with_section(good, name, change), words);
  };
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  // The section "rows": R, 2 text fields (2, 9), 2 vector fields (1 with dim 3, 4 with dim 2).
  for (const uint32_t rows : {0U, 4U, 6U, 0xFFFFFFFEU}) refused("rows", "section ids.starts has", put<uint32_t>(0, rows));
  refused("rows", "rows and fields", put<uint32_t>(0, 0xFFFFFFFFU));
  for (const uint64_t count : {uint64_t{0}, uint64_t{1}, uint64_t{3}, max, max / 4 + 1}) {
    refused("rows", "rows and fields", [=](Bytes& b) { put_at(b, 4, count); });
    refused("rows", "rows and fields", [=](Bytes& b) { put_at(b, 20, count); });
  }
  refused("rows", "do not rise", put<uint32_t>(3, 9));  // the text fields 9 and 9
  refused("rows", "do not rise", put<uint32_t>(3, 10));
  refused("rows", "do not rise", put<uint32_t>(7, 4));  // the vector fields 4 and 4
  refused("rows", "section vectors.3.rows is missing", put<uint32_t>(7, 3));
  refused("rows", "dimension 0", put<uint32_t>(8, 0));
  for (const uint32_t dim : {2U, 4U, 0xFFFFFFFFU}) refused("rows", "section vectors.1.data has", put<uint32_t>(8, dim));
  for (const char* name : {"ids.starts", "metadata.starts", "text.2.starts"}) {
    refused(name, "points outside", put<uint64_t>(0, 1));
    refused(name, "points outside", put<uint64_t>(2, max));
    refused(name, "points outside", put<uint64_t>(5, 0));
    refused(name, "points outside", put<uint64_t>(5, max));
    refused(name, "points outside", put<uint64_t>(5, 1000000));
  }
  refused("text.9.present", "names a row that does not exist", [](Bytes& b) { b[0] = 0x20; });  // row 5 of 5
  refused("vectors.4.rows", "do not rise or do not exist", put<uint32_t>(1, 5));                // the rows 1 and 5 of 5
  refused("vectors.4.rows", "do not rise or do not exist", put<uint32_t>(1, 1));
  refused("vectors.4.rows", "do not rise or do not exist", put<uint32_t>(0, 4));
}

TEST_CASE("a full list of rows is refused, because an empty list has that meaning") {
  SegmentContent c = sample_content(2);
  c.vectors[4] = {1, {1}, {7}};
  Bytes bad = with_section(segment_bytes(c), "vectors.4.rows", [](Bytes& b) {
    b.resize(8);
    put_at(b, 0, uint32_t{0});
    put_at(b, 4, uint32_t{1});
  });
  expect_refused(bad, "must be empty");
}

TEST_CASE("text bytes for a row without a text are refused") {
  SegmentContent c = sample_content(3);
  c.texts[2] = {"abc", "de", "f"};
  const Bytes file = segment_bytes(c);
  expect_refused(with_section(file, "text.2.present", [](Bytes& b) { b[0] = 0x05; }),
                 "bytes for a row without a text");
}

TEST_CASE("an id table that does not lead to every row is refused") {
  const Watchdog watchdog(20);
  const Bytes good = segment_bytes(sample_content(5));
  const auto table = [&](const std::function<void(std::vector<uint32_t>&)>& change) {
    return with_section(good, "ids.table", [&](Bytes& bytes) {
      std::vector<uint32_t> places(bytes.size() / 4);
      std::memcpy(places.data(), bytes.data(), bytes.size());
      change(places);
      std::memcpy(bytes.data(), places.data(), bytes.size());
    });
  };
  expect_refused(table([](auto& places) { std::ranges::fill(places, 0U); }), "does not lead to row");
  expect_refused(table([](auto& places) { std::ranges::fill(places, 1U); }), "does not lead to row");
  expect_refused(table([](auto& places) { std::ranges::fill(places, 6U); }), "names a row that does not exist");
  expect_refused(table([](auto& places) { *std::ranges::find(places, 3U) = 0; }), "does not lead to row");
  expect_refused(table([](auto& places) { *std::ranges::find(places, 3U) = 2; }), "does not lead to row");
}

TEST_CASE("two rows with one id are refused") {
  SegmentContent c;
  c.ids = {"aa", "bb"};
  c.metadata.resize(2);
  expect_refused(with_section(segment_bytes(c), "ids.bytes", [](Bytes& b) { b = bytes_of("aaaa"); }),
                 "does not lead to row");
}

TEST_CASE("random changes of a segment with right checksums never crash the reader") {
  const Bytes good = segment_bytes(sample_content(9));
  const Layout l = layout_of(good);
  const uint64_t seed = seed_or(17);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  int opened = 0;
  for (int run = 0; run < 4000; ++run) {
    CAPTURE(run);
    Bytes bad = good;
    for (uint64_t changes = 1 + random() % 3; changes > 0; --changes) {
      const uint64_t at = kHeader + random() % (l.footer_at - kHeader);
      bad[at] = random() % 2 == 0 ? static_cast<uint8_t>(random()) : static_cast<uint8_t>(random() % 2 * 0xFF);
    }
    repair(bad, l);
    OneFile disk(bad);
    const auto reader = open_sample(disk.fs());
    if (reader.ok()) {
      ++opened;
      use_everything(*reader.value());
    } else {
      CHECK_CODE(reader.status(), Code::kDamaged);
    }
  }
  CHECK(opened > 100);  // changed texts, metadata and floats are valid content
}
