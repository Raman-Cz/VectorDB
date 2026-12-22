// Damaged and hostile segment files. A hostile file has correct checksums and wrong numbers.
#include <bit>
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

std::string eight_digits(uint64_t number) {
  const std::string digits = std::to_string(number);
  return std::string(8 - digits.size(), '0') + digits;
}

// Ids whose search starts at place 0 of the table for `count` rows, found by trying numbers. The
// place is computed here from the rule in D28 and not with the code under test.
std::vector<std::string> colliding_ids(uint32_t count) {
  const uint64_t places = std::bit_ceil(uint64_t{2} * count);
  std::vector<std::string> ids;
  for (uint64_t number = 0; ids.size() < count; ++number) {
    std::string id = eight_digits(number);
    if (siphash(as_bytes(id), kKey) % places == 0) ids.push_back(std::move(id));
  }
  return ids;
}

const std::vector<std::string> kNumberSections = {"rows", "ids.starts", "metadata.starts", "text.2.starts", "text.2.present",
                                                  "text.9.starts", "text.9.present", "vectors.1.rows", "vectors.4.rows"};

}  // namespace

TEST_CASE("one flipped bit in a segment is never a wrong answer") {
  const SegmentContent content = sample_content(4);
  const Bytes good = segment_bytes(content);
  OneFile disk(good);
  for (uint64_t at = 0; at < good.size(); ++at) {
    CAPTURE(at);
    const OneFlip flip(disk, at * 8 + at % 8);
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

TEST_CASE("a segment of another number or database is refused") {
  OneFile disk(segment_bytes(sample_content(4)));
  CHECK_CODE(SegmentReader::open(disk.fs(), "db", id16(2), 34, kKey, std::nullopt).status(), Code::kDamaged);
  REQUIRE_OK(disk.fs().rename("db/00000034.seg", "db/00000035.seg"));
  CHECK_CODE(SegmentReader::open(disk.fs(), "db", id16(1), 35, kKey, std::nullopt).status(), Code::kDamaged);
  REQUIRE_OK(disk.fs().rename("db/00000035.seg", "db/00000034.seg"));
  REQUIRE_OK(open_sample(disk.fs()).status());
}

TEST_CASE("every number of a segment can be replaced by any other without a crash") {
  const Bytes good = segment_bytes(sample_content(5));
  int refused = 0;
  int opened = 0;  // of the files that really changed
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
        if (bad == good) continue;
        OneFile disk(bad);
        const auto reader = open_sample(disk.fs());
        ++(reader.ok() ? opened : refused);
        if (reader.ok()) {
          use_everything(*reader.value());
        } else {
          check_refused_by_a_rule(reader.status());
        }
      }
    }
  }
  CHECK(refused > 200);
  CHECK(opened > 10);  // for example another valid row number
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
  const Bytes good = segment_bytes(sample_content(5));  // 5 rows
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

TEST_CASE("two rows with one id are refused") {
  SegmentContent c;
  c.ids = {"aa", "bb"};
  c.metadata.resize(2);
  expect_refused(with_section(segment_bytes(c), "ids.bytes", [](Bytes& b) { b = bytes_of("aaaa"); }),
                 "the rows 0 and 1 have the same id");
}

TEST_CASE("ids that all start at the same place are refused, and the work stays small") {
  constexpr uint32_t kIds = 400;
  const std::vector<std::string> colliding = colliding_ids(kIds);
  std::string all;
  for (const std::string& id : colliding) all += id;
  SegmentContent c;
  for (uint32_t row = 0; row < kIds; ++row) c.ids.push_back(eight_digits(row));  // the same lengths, normal places
  c.metadata.resize(kIds);
  expect_refused(with_section(segment_bytes(c), "ids.bytes", [&](Bytes& b) { b = bytes_of(all); }), "collide on purpose");
  // The writer refuses what no reader would accept.
  c.ids = colliding;
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  const Status refused = write_sample(fs, c).status();
  CHECK_CODE(refused, Code::kInvalidArgument);
  CHECK(refused.message().find("collide on purpose") != std::string::npos);
  // A few collisions are normal. All of these ids and no other are found.
  c.ids.resize(40);
  c.metadata.resize(40);
  OneFile disk(segment_bytes(c));
  const auto reader = must(open_sample(disk.fs()));
  check_same_content(*reader, c);
  for (uint32_t row = 40; row < kIds; ++row) CHECK_FALSE(reader->find(colliding[row]).has_value());
}

TEST_CASE("random changes of a segment with right checksums never crash the reader") {
  const Bytes good = segment_bytes(sample_content(9));
  const Layout l = layout_of(good);
  const uint64_t seed = seed_or(17);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  uint64_t opened = 0;
  uint64_t refused = 0;
  for (uint64_t run = 0; run < seeds(4000); ++run) {
    CAPTURE(run);
    Bytes bad = good;
    for (uint64_t changes = 1 + random() % 3; changes > 0; --changes) {
      const uint64_t at = kHeader + random() % (l.footer_at - kHeader);
      bad[at] = random() % 2 == 0 ? static_cast<uint8_t>(random()) : static_cast<uint8_t>(random() % 2 * 0xFF);
    }
    repair(bad, l);
    if (bad == good) continue;
    OneFile disk(bad);
    const auto reader = open_sample(disk.fs());
    ++(reader.ok() ? opened : refused);
    if (reader.ok()) {
      use_everything(*reader.value());
    } else {
      check_refused_by_a_rule(reader.status());
    }
  }
  CHECK(opened > seeds(4000) / 40);  // changed texts, metadata and floats are valid content
  CHECK(refused > seeds(4000) / 40);
}
