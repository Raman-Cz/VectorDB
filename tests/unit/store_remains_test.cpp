// What salvage can read from a damaged segment: only values that were stored, and everything whose
// chunks are good.
#include <algorithm>

#include "base/plant.h"
#include "build_kind.h"
#include "store/segment_format.h"
#include "store/segment_remains.h"
#include "store_test_segments.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

struct Lost {
  uint64_t ids = 0;
  uint64_t metadata = 0;
  std::map<uint32_t, uint64_t> texts;
  std::map<uint32_t, uint64_t> vectors;
  uint64_t all() const {
    uint64_t sum = ids + metadata;
    for (const auto& [field, count] : texts) sum += count;
    for (const auto& [field, count] : vectors) sum += count;
    return sum;
  }
};

constexpr uint64_t kSeeds = kFastBuild ? 60 : 8;
const std::map<uint32_t, uint32_t> kDims = {{1, 3}, {4, 2}, {7, 5}};  // field 7 is not in the file
const std::vector<uint32_t> kTexts = {2, 3, 9};                      // field 3 is not in the file

Result<std::unique_ptr<SegmentRemains>> open_remains(OneFile& disk) {
  return SegmentRemains::open(disk.fs(), "db", id16(1), 34);
}

std::optional<std::vector<float>> vector_of(const SegmentContent& c, uint32_t field, uint32_t row) {
  const auto column = c.vectors.find(field);
  if (column == c.vectors.end()) return std::nullopt;
  size_t slot = row;
  if (!column->second.rows.empty()) {
    const auto at = std::ranges::lower_bound(column->second.rows, row);
    if (at == column->second.rows.end() || *at != row) return std::nullopt;
    slot = static_cast<size_t>(at - column->second.rows.begin());
  }
  const auto begin = column->second.data.begin() + static_cast<std::ptrdiff_t>(slot * column->second.dim);
  return std::vector<float>(begin, begin + column->second.dim);
}

template <class T, class U>
bool fits(const RowPart<T>& part, const std::optional<U>& stored) {
  if (part.lost) return !part.value.has_value();
  return part.value.has_value() == stored.has_value() && (!stored.has_value() || std::ranges::equal(*part.value, *stored));
}

// Every value is the stored one, or it is marked as lost.
Lost compare(SegmentRemains& remains, const SegmentContent& c) {
  Lost lost;
  REQUIRE(remains.row_count() == c.ids.size());
  remains.start(kDims, kTexts);
  for (uint32_t row = 0; row < remains.row_count(); ++row) {
    RowRemains found = remains.next();
    bool good = fits(found.id, std::optional(c.ids[row]));
    lost.ids += found.id.lost ? 1 : 0;
    if (!found.id.lost) {
      good = good && fits(found.metadata, std::optional(c.metadata[row]));
      lost.metadata += found.metadata.lost ? 1 : 0;
      for (const uint32_t field : kTexts) {
        const auto stored = c.texts.contains(field) ? c.texts.at(field)[row] : std::nullopt;
        good = good && fits(found.texts[field], stored);
        lost.texts[field] += found.texts[field].lost ? 1 : 0;
      }
      for (const auto& [field, dim] : kDims) {
        good = good && fits(found.vectors[field], vector_of(c, field, row));
        lost.vectors[field] += found.vectors[field].lost ? 1 : 0;
      }
    }
    if (good) continue;  // a REQUIRE for each row costs more than the reader
    CAPTURE(row);
    REQUIRE(good);
  }
  return lost;
}

// Where a section is in the file.
std::pair<uint64_t, uint64_t> place_of(const Bytes& bytes, const std::string& section) {
  OneFile disk(bytes);
  const ContainerReader reader = must(disk.open());
  return {must(reader.position_of(section)), must(reader.length(section))};
}

}  // namespace

TEST_CASE("a good segment gives everything back, and no fault") {
  for (const uint32_t rows : {0U, 1U, 7U, 500U, 20'000U}) {
    CAPTURE(rows);
    const SegmentContent content = sample_content(rows);
    OneFile disk(segment_bytes(content));
    const auto remains = must(open_remains(disk));
    CHECK(remains->faults().empty());
    CHECK(remains->find_bad_parts().empty());
    CHECK(compare(*remains, content).all() == 0);
    CHECK(must(remains->extra("codes.1")) == content.extra.at("codes.1"));
  }
}

TEST_CASE("a wrong length in the footer never makes rows disappear without a word") {
  const SegmentContent content = sample_content(500);
  OneFile disk(segment_bytes(content));
  const Bytes bytes = *disk.fs().content(disk.path());
  for (const std::string& section : {format::kIdStarts, format::kMetadataStarts}) {
    // The list in the footer holds the name, then 8 bytes for the place and 8 bytes for the length.
    const auto entry = std::find_end(bytes.begin(), bytes.end(), section.begin(), section.end());
    REQUIRE(entry != bytes.end());
    const uint64_t length_at = static_cast<uint64_t>(entry - bytes.begin()) + section.size() + 8;
    REQUIRE(number_at<uint64_t>(bytes, length_at) == 501 * 8);
    uint64_t usable = 0;
    for (uint64_t bit = 3; bit < 8; ++bit) {  // 1, 2, 4, 8 and 16 rows more or less
      CAPTURE(section);
      CAPTURE(bit);
      const OneFlip flip(disk, 8 * length_at + bit);
      const auto remains = open_remains(disk);
      if (!remains.ok()) continue;  // the next section does not fit to this length
      ++usable;
      CHECK(remains.value()->row_count() == 500);
      const auto& faults = remains.value()->faults();
      CHECK(std::ranges::any_of(faults, [](const std::string& fault) { return fault.find("do not agree on the number of rows") != std::string::npos; }));
      static_cast<void>(compare(*remains.value(), content));
    }
    CHECK(usable > 0);
  }
}

TEST_CASE("one flipped bit costs at most one chunk, and it is always reported") {
  const uint32_t rows = 20'000;
  const SegmentContent content = sample_content(rows);
  OneFile disk(segment_bytes(content));
  const Bytes bytes = *disk.fs().content(disk.path());
  const Layout layout = layout_of(bytes);
  REQUIRE(layout.chunks > 15);
  const uint64_t seed = seed_or(1);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  uint64_t refused = 0;
  const auto try_bit = [&](uint64_t bit) {
    CAPTURE(bit);
    const OneFlip flip(disk, bit);
    const auto remains = open_remains(disk);
    const bool in_list = bit / 8 >= layout.footer_at && bit / 8 < layout.checksums_at;
    if (!remains.ok()) {
      CHECK_CODE(remains.status(), Code::kDamaged);
      CHECK(in_list);  // the list of the sections is the only place that costs the whole file
      ++refused;
      return;
    }
    const auto parts = remains.value()->find_bad_parts();
    CHECK(remains.value()->faults().size() + parts.size() > 0);
    CHECK(parts.size() <= 1);
    if (in_list) {
      static_cast<void>(compare(*remains.value(), content));  // a wrong name can cost a whole field
      return;
    }
    // 64 KiB hold at most 8,192 starts of items.
    CHECK(compare(*remains.value(), content).all() <= 5 * 8'193);
  };
  const int runs = kFastBuild ? 150 : 10;
  for (int run = 0; run < runs; ++run) try_bit(random() % (bytes.size() * 8));
  for (int run = 0; run < runs; ++run) try_bit(layout.footer_at * 8 + random() % ((bytes.size() - layout.footer_at) * 8));
  for (uint64_t bit = layout.tail_at * 8; bit < bytes.size() * 8; bit += kFastBuild ? 5 : 43) try_bit(bit);
  CHECK(refused > 0);
}

TEST_CASE("each section that is damaged alone costs only what it holds") {
  const uint32_t rows = 60'000;
  const SegmentContent content = sample_content(rows);
  const Bytes bytes = segment_bytes(content);
  const auto losses_with_bad = [&](const std::string& section) {
    CAPTURE(section);
    const auto [at, length] = place_of(bytes, section);
    OneFile disk(bytes);
    // The chunk in the middle of the section must hold nothing else, so that the test knows what is lost.
    const uint64_t middle = kHeader + ((at + length / 2 - kHeader) / kChunk) * kChunk;
    REQUIRE(middle >= at);
    REQUIRE(middle + kChunk <= at + length);
    REQUIRE(disk.fs().flip_bit(disk.path(), (middle + 100) * 8));
    const auto remains = must(open_remains(disk));
    const auto parts = remains->find_bad_parts();
    REQUIRE(parts.size() == 1);
    CHECK(parts[0].at == middle);
    CHECK(parts[0].bytes == kChunk);
    CHECK(parts[0].sections == std::vector<std::string>{section});
    return compare(*remains, content);
  };
  Lost lost = losses_with_bad("ids.starts");
  CHECK(lost.ids == 8'193);  // one more: the end of an item is the start of the next one
  CHECK(lost.all() == lost.ids);
  lost = losses_with_bad("ids.bytes");
  CHECK(lost.ids > 3'000);
  CHECK(lost.all() == lost.ids);
  lost = losses_with_bad("metadata.bytes");
  CHECK(lost.metadata > 2'000);
  CHECK(lost.all() == lost.metadata);
  lost = losses_with_bad("text.2.starts");
  CHECK(lost.texts[2] > 5'000);
  CHECK(lost.all() == lost.texts[2]);
  lost = losses_with_bad("text.2.bytes");
  CHECK(lost.texts[2] > 1'000);
  CHECK(lost.all() == lost.texts[2]);
  lost = losses_with_bad("vectors.1.data");
  CHECK(lost.vectors[1] >= kChunk / 12);
  CHECK(lost.all() == lost.vectors[1]);
  // Nobody knows which rows had a vector. The reader must not say that they had none.
  lost = losses_with_bad("vectors.4.rows");
  CHECK(lost.vectors[4] >= kChunk / 4);
  CHECK(lost.all() == lost.vectors[4]);
}

TEST_CASE("a file without its end, or of another database, gives nothing") {
  const SegmentContent content = sample_content(500);
  const Bytes bytes = segment_bytes(content);
  for (const uint64_t size : {uint64_t{0}, uint64_t{100}, kHeader, uint64_t{bytes.size() / 2}, uint64_t{bytes.size() - 1}}) {
    CAPTURE(size);
    OneFile disk(ByteSpan(bytes).first(size));
    CHECK_CODE(open_remains(disk).status(), Code::kDamaged);
  }
  OneFile disk(bytes);
  CHECK_CODE(SegmentRemains::open(disk.fs(), "db", id16(2), 34).status(), Code::kDamaged);
  CHECK_CODE(SegmentRemains::open(disk.fs(), "db", id16(1), 35).status(), Code::kNotFound);
  Bytes newer = bytes;
  put_at(newer, 8, uint32_t{2});
  repair(newer, layout_of(newer));
  OneFile other(newer);
  const Status status = open_remains(other).status();
  CHECK_CODE(status, Code::kDamaged);
  CHECK(status.message().find("newer vecwell") != std::string::npos);
}

TEST_CASE("numbers that lie, with right checksums, cost no time and give no wrong value") {
  const Watchdog watchdog(60);
  const uint32_t rows = 5'000;
  const SegmentContent content = sample_content(rows);
  const Bytes bytes = segment_bytes(content);
  const uint64_t id_bytes = place_of(bytes, "ids.bytes").second;
  const std::vector<std::tuple<std::string, std::string, std::function<void(Bytes&)>>> lies = {
      {"every id is the whole section", "ids.starts", [&](Bytes& b) {
         for (uint64_t i = 0; i <= rows; ++i) put_at(b, i * 8, i % 2 == 0 ? uint64_t{0} : id_bytes);
       }},
      {"starts that fall", "ids.starts", [&](Bytes& b) {
         for (uint64_t i = 0; i <= rows; ++i) put_at(b, i * 8, uint64_t{rows - i});
       }},
      {"starts far outside", "metadata.starts", [&](Bytes& b) { put_at(b, 80, ~uint64_t{0}); }},
      {"row numbers that fall", "vectors.4.rows", [&](Bytes& b) { put_at(b, 40, uint32_t{0}); }},
      {"row numbers above the rows", "vectors.4.rows", [&](Bytes& b) { put_at(b, 40, ~uint32_t{0}); }},
      {"a column that is too short", "vectors.1.data", [&](Bytes& b) { b.resize(b.size() - 4); }},
  };
  for (const auto& [name, section, change] : lies) {
    CAPTURE(name);
    OneFile disk(with_section(bytes, section, change));
    const auto remains = must(open_remains(disk));
    CHECK(remains->find_bad_parts().empty());
    remains->start(kDims, kTexts);
    uint64_t given = 0;
    uint64_t lost = 0;
    for (uint32_t row = 0; row < rows; ++row) {
      const RowRemains found = remains->next();
      given += found.id.value ? found.id.value->size() : 0;
      lost += found.id.lost || found.metadata.lost ? 1 : 0;
      for (const auto& [field, vector] : found.vectors) lost += vector.lost ? 1 : 0;
    }
    CHECK(given <= id_bytes);
    CHECK(lost > 0);
  }
}

TEST_CASE("random bursts of wrong bytes: only stored values come back") {
  const SegmentContent content = sample_content(20'000);
  const Bytes bytes = segment_bytes(content);
  const uint64_t first = seed_or(1);
  uint64_t opened = 0;
  for (uint64_t seed = first; seed < first + kSeeds; ++seed) {
    CAPTURE(seed);
    std::mt19937_64 random(seed);
    Bytes damaged_bytes = bytes;
    for (uint64_t bursts = 1 + random() % 4; bursts > 0; --bursts) {
      const uint64_t length = uint64_t{512} << (random() % 6);
      const uint64_t at = random() % (bytes.size() / 512) * 512;
      for (uint64_t i = at; i < std::min<uint64_t>(at + length, bytes.size()); ++i) damaged_bytes[i] = static_cast<uint8_t>(random());
    }
    OneFile disk(damaged_bytes);
    const auto remains = open_remains(disk);
    if (!remains.ok()) continue;
    ++opened;
    static_cast<void>(compare(*remains.value(), content));
  }
  CHECK(opened > kSeeds / 2);
}
