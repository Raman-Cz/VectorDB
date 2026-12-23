// The manifest comes back as it was, and a manifest that breaks a rule or is damaged is refused.
#include <algorithm>
#include <functional>
#include <limits>

#include "store_test_manifests.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
constexpr uint64_t kHighest = uint64_t{1} << 62;  // the highest number of a manifest

void round_trip(const Manifest& manifest) { CHECK(must(read_bytes(manifest_bytes(manifest))) == manifest); }

void expect_damaged(const Bytes& bytes, const std::string& words) {
  const auto result = read_bytes(bytes);
  REQUIRE_FALSE(result.ok());
  CHECK_CODE(result.status(), Code::kDamaged);
  CHECK_MESSAGE(result.status().message().find(words) != std::string::npos, result.status().message());
}

// Gives a schema so many fields of each kind, with valid numbers and names.
void fill(Schema& schema, uint32_t vectors, uint32_t texts, uint32_t fields) {
  schema.vectors.clear();
  schema.texts.clear();
  schema.fields.clear();
  uint32_t next = 1;
  for (uint32_t i = 0; i < vectors; ++i, ++next) schema.vectors.push_back({next, std::to_string(next), 4, 1, ""});
  for (uint32_t i = 0; i < texts; ++i, ++next) schema.texts.push_back({next, std::to_string(next)});
  for (uint32_t i = 0; i < fields; ++i, ++next) schema.fields.push_back({next, std::to_string(next), 1});
  schema.next_field_id = next;
  schema.default_vector = 0;
}

// The sample manifest with one changed section and correct checksums.
Bytes with_section(const std::string& name, const std::function<void(Bytes&)>& change) {
  OneFile disk(manifest_bytes(sample_manifest()), "MANIFEST");
  const auto reader = must(disk.open(kManifestIdentity));
  REQUIRE(reader.has(name));
  Sections sections;
  for (const std::string& each : reader.names()) {
    sections.emplace_back(each, must(reader.read(each)));
    if (each == name) change(sections.back().second);
  }
  return container_bytes(sections, kManifestIdentity);
}

}  // namespace

TEST_CASE("a manifest comes back as it was written") {
  round_trip({});
  round_trip(sample_manifest());
  Manifest m = sample_manifest();
  m.generation = m.epoch = m.flushed_seq = m.durable_group = m.first_group = m.next_file_number = m.next_collection = kHighest;
  m.purge_started = m.purge_completed = kHighest;
  round_trip(m);
}

TEST_CASE("many segments with many marks come back as they were") {
  const uint64_t seed = seed_or(3);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  Manifest m = sample_manifest();
  m.segments.clear();
  m.next_file_number = 100000;
  for (uint64_t i = 0; i < 300; ++i) {
    SegmentEntry segment;
    segment.number = 1000 + 2 * i;
    segment.collection = i % 5 == 0 ? 2 : 7;
    segment.row_count = static_cast<uint32_t>(random() % 3000);
    segment.bytes = random();
    if (i % 3 == 0 && segment.collection == 7) segment.graphs[1] = 1001 + 2 * i;
    const uint64_t share = random() % 101;  // percent of the rows, from none to all
    for (uint32_t row = 0; row < segment.row_count; ++row) {
      if (random() % 100 < share) segment.marks.push_back(row);
    }
    if (!segment.marks.empty()) segment.oldest_mark_ms = random();
    m.segments.push_back(segment);
  }
  round_trip(m);
}

TEST_CASE("marks around the border of the two stored forms keep their rows and stay small") {
  for (const uint32_t rows : {1U, 7U, 8U, 9U, 31U, 32U, 33U, 64U, 255U, 256U, 257U}) {
    for (uint32_t count = 0; count <= std::min(rows, 12U); ++count) {
      CAPTURE(rows);
      CAPTURE(count);
      Manifest m = sample_manifest();
      SegmentEntry& segment = m.segments[2];
      segment.row_count = rows;
      const size_t without = manifest_bytes(m).size();
      for (uint32_t i = 0; i < count; ++i) segment.marks.push_back(rows - count + i);  // the last rows
      if (count > 0) segment.oldest_mark_ms = 1;
      round_trip(m);
      CHECK(manifest_bytes(m).size() <= without + (rows + 7) / 8 + 64);  // 64: the padding
    }
  }
}

TEST_CASE("each rule of check_manifest is checked") {
  REQUIRE_OK(check_manifest({}));
  REQUIRE_OK(check_manifest(sample_manifest()));
  const auto refused = [](const std::string& words, const std::function<void(Manifest&)>& change) {
    CAPTURE(words);
    Manifest bad = sample_manifest();
    change(bad);
    const Status status = check_manifest(bad);
    CHECK_CODE(status, Code::kInvalidArgument);
    CHECK_MESSAGE(status.message().find(words) != std::string::npos, status.message());
    if (status.ok()) return;
    // The same rule holds at each publish, and nothing reaches the disk.
    SimFs fs(1);
    REQUIRE_OK(fs.create_folder("db"));
    CHECK_CODE(publish_manifest(fs, "db", bad), Code::kInvalidArgument);
    CHECK(must(fs.list("db")).empty());
  };
  refused("next number", [](Manifest& m) { m.next_file_number = 0; });
  refused("next number", [](Manifest& m) { m.next_collection = 0; });
  refused("highest synced group", [](Manifest& m) { m.first_group = 0; });
  refused("highest synced group", [](Manifest& m) { m.first_group = m.durable_group + 2; });
  refused("highest synced group", [](Manifest& m) { m.first_group = kMax; });
  refused("purge", [](Manifest& m) { m.purge_completed = m.purge_started + 1; });
  refused("purge", [](Manifest& m) { m.purge_started = m.flushed_seq + 1; });
  refused("default vector", [](Manifest& m) { m.schemas[0].default_vector = 3; });  // check_schema is called
  // The limits of a schema. The numbers are written here a second time.
  const std::string long_name(513, 'n');
  refused("collection name is empty or too long", [&](Manifest& m) { m.schemas[0].name = long_name; });
  refused("name of a vector field is too long", [&](Manifest& m) { m.schemas[0].vectors[0].name = long_name; });
  refused("name of a text field is too long", [&](Manifest& m) { m.schemas[0].texts[0].name = long_name; });
  refused("name of a metadata field is too long", [&](Manifest& m) { m.schemas[0].fields[0].name = long_name; });
  refused("model name of v1 is too long", [&](Manifest& m) { m.schemas[0].vectors[0].model = long_name; });
  refused("too many vector fields", [](Manifest& m) { fill(m.schemas[0], 17, 0, 0); });
  refused("too many text fields", [](Manifest& m) { fill(m.schemas[0], 0, 257, 0); });
  refused("too many metadata fields", [](Manifest& m) { fill(m.schemas[0], 0, 0, 257); });
  refused("not below the next one", [](Manifest& m) { m.next_collection = 7; });
  refused("same number", [](Manifest& m) { m.schemas[1].collection = 7; });
  refused("same name", [](Manifest& m) { m.schemas[1].name = "docs"; });
  refused("oldest log", [](Manifest& m) { m.oldest_log = 50; });
  refused("segment 10: its file number", [](Manifest& m) {
    m.next_file_number = 10;
    m.oldest_log = 0;
  });
  refused("segment 0: its file number", [](Manifest& m) { m.segments[1].number = 0; });
  refused("segment 10: its file number", [](Manifest& m) { m.segments[1].number = 10; });
  refused("segment 40: its file number", [](Manifest& m) { m.segments[1].number = 40; });  // the log
  refused("segment 20: its file number", [](Manifest& m) { m.segments[1].number = 20; });  // a graph
  refused("segment 50: its file number", [](Manifest& m) { m.segments[1].number = 50; });
  refused("unknown collection", [](Manifest& m) { m.segments[1].collection = 3; });
  refused("file number of a graph", [](Manifest& m) { m.segments[2].graphs[1] = 0; });
  refused("file number of a graph", [](Manifest& m) { m.segments[2].graphs[1] = 10; });
  refused("file number of a graph", [](Manifest& m) { m.segments[2].graphs[1] = 20; });
  refused("file number of a graph", [](Manifest& m) { m.segments[2].graphs[1] = 50; });
  refused("belongs to field 0", [](Manifest& m) { m.segments[2].graphs = {{0, 22}}; });
  refused("belongs to field 2", [](Manifest& m) { m.segments[2].graphs = {{2, 22}}; });  // a text field
  refused("belongs to field 4", [](Manifest& m) { m.segments[2].graphs = {{4, 22}}; });  // a metadata field
  refused("belongs to field 6", [](Manifest& m) { m.segments[2].graphs = {{6, 22}}; });  // never given out
  refused("do not rise", [](Manifest& m) { m.segments[1].marks = {1, 2, 2}; });
  refused("do not rise", [](Manifest& m) { m.segments[1].marks = {5, 2}; });
  refused("row that does not exist", [](Manifest& m) { m.segments[1].marks = {1, 20}; });
  refused("no mark", [](Manifest& m) { m.segments[2].oldest_mark_ms = 1; });
}

TEST_CASE("the largest allowed numbers are not refused") {
  Manifest m = sample_manifest();
  m.first_group = m.durable_group + 1;
  m.purge_started = m.purge_completed = m.flushed_seq;
  m.next_collection = 8;
  m.next_file_number = 41;
  m.segments[1].marks = {19};
  m.oldest_log = 40;
  fill(m.schemas[0], 16, 256, 256);
  const std::string longest(512, 'n');
  m.schemas[0].name = longest;
  m.schemas[0].vectors[0] = {1, longest, 8192, 1, longest};
  m.schemas[0].texts[0].name = longest;
  m.schemas[0].fields[0].name = longest;
  REQUIRE_OK(check_manifest(m));
  round_trip(m);
}

// The fuzz target "requests" found this. With a next file number of 2^64 - 3, a database opened once,
// and its own manifest was refused at the next open: the number after the last one is 0.
TEST_CASE("a number that leaves no room for the next ones is refused") {
  const std::vector<std::pair<std::string, uint64_t Manifest::*>> numbers = {
      {"generation", &Manifest::generation},       {"epoch", &Manifest::epoch},
      {"next file", &Manifest::next_file_number},  {"next collection", &Manifest::next_collection},
      {"flushed seq", &Manifest::flushed_seq},     {"durable group", &Manifest::durable_group}};
  for (const auto& [name, number] : numbers) {
    CAPTURE(name);
    Manifest m = sample_manifest();
    m.*number = kHighest;
    REQUIRE_OK(check_manifest(m));
    round_trip(m);
    for (const uint64_t too_high : {kHighest + 1, kMax - 1, kMax}) {
      m.*number = too_high;
      const Status status = check_manifest(m);
      CHECK_CODE(status, Code::kInvalidArgument);
      CHECK_MESSAGE(status.message().find("no database reaches") != std::string::npos, status.message());
    }
  }
}

TEST_CASE("a missing manifest is not found, and an empty or cut one is damaged") {
  SimFs fs(1);
  CHECK_CODE(read_manifest(fs, "db").status(), Code::kNotFound);
  REQUIRE_OK(fs.create_folder("db"));
  CHECK_CODE(read_manifest(fs, "db").status(), Code::kNotFound);
  const Bytes good = manifest_bytes(sample_manifest());
  for (size_t length = 0; length < good.size(); ++length) {
    CAPTURE(length);
    expect_damaged(Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(length)), "MANIFEST: ");
  }
}

TEST_CASE("one flipped bit at any byte of a manifest is damage") {
  const Bytes good = manifest_bytes(sample_manifest());
  OneFile disk(good, "MANIFEST");
  CHECK(must(read_manifest(disk.fs(), "db")) == sample_manifest());
  for (uint64_t at = 0; at < good.size(); ++at) {
    CAPTURE(at);
    const bool each_bit = at < 64 || at >= kHeader - 4;
    for (unsigned bit = each_bit ? 0 : at % 8; bit < 8; bit += each_bit ? 1 : 8) {
      const OneFlip flip(disk, at * 8 + bit);
      const auto result = read_manifest(disk.fs(), "db");
      REQUIRE_FALSE(result.ok());
      CHECK_CODE(result.status(), Code::kDamaged);
    }
  }
}

TEST_CASE("a file of another kind or number is not a manifest") {
  OneFile disk(manifest_bytes(sample_manifest()), "MANIFEST");
  const auto reader = must(disk.open(kManifestIdentity));
  Sections sections;
  for (const std::string& name : reader.names()) sections.emplace_back(name, must(reader.read(name)));
  expect_damaged(container_bytes(sections, {FileKind::kSegment, id16(1), 0}), "kind 2");
  expect_damaged(container_bytes(sections, {FileKind::kManifest, id16(1), 3}), "number 3");
}

TEST_CASE("an unreadable manifest is a read error and not damage") {
  OneFile disk(manifest_bytes(sample_manifest()), "MANIFEST");
  disk.fs().set_unreadable("db/MANIFEST", true);
  CHECK_CODE(read_manifest(disk.fs(), "db").status(), Code::kIoError);
}

TEST_CASE("hostile numbers in a manifest with right checksums are refused") {
  const auto refused = [](const std::string& name, const std::string& words, const std::function<void(Bytes&)>& change) {
    CAPTURE(name);
    expect_damaged(with_section(name, change), words);
  };
  const auto put = [](uint64_t at, auto value) { return [=](Bytes& b) { put_at(b, at, value); }; };
  // state: the secret, then 10 numbers.
  refused("state", "a next number is 0", put(16 + 2 * 8, uint64_t{0}));
  refused("state", "highest synced group", put(16 + 6 * 8, kMax));
  refused("state", "purge numbers", put(16 + 9 * 8, kMax));
  for (const uint64_t place : {0U, 1U, 2U, 3U, 4U, 7U}) refused("state", "no database reaches", put(16 + place * 8, kMax));
  refused("state", "wrong length", [](Bytes& b) { b.pop_back(); });
  refused("state", "wrong length", [](Bytes& b) { b.push_back(0); });
  refused("state", "wrong length", [](Bytes& b) { b.clear(); });
  for (const uint64_t count : {uint64_t{0}, uint64_t{1}, kMax, uint64_t{1} << 40}) {
    refused("schemas", "wrong length", put(0, count));
    refused("segments", "wrong length", put(0, count));
  }
  refused("schemas", "a stored schema is incomplete", [](Bytes& b) { b.resize(b.size() - 1); });
  refused("schemas", "not below the next one", put(8, uint64_t{9}));
  // The first segment: number 8, collection 16, rows 24, size 28, graph count 36, graphs 44 and 56,
  // oldest mark 68, mark count 76, marks 84, 88 and 92.
  refused("segments", "its file number", put(8, kMax));
  refused("segments", "unknown collection", put(16, uint64_t{8}));
  for (const uint32_t rows : {0U, 2U}) refused("segments", "number of marks", put(24, rows));
  refused("segments", "graphs do not rise", put(56, uint32_t{1}));
  refused("segments", "graphs do not rise", put(44, uint32_t{4}));
  refused("segments", "file number of a graph", put(48, kMax));
  for (const uint64_t count : {uint64_t{1001}, uint64_t{1} << 62, kMax}) refused("segments", "number of marks", put(76, count));
  refused("segments", "marks do not rise", put(88, uint32_t{0}));
  refused("segments", "row that does not exist", put(92, uint32_t{1000}));
  // The second segment starts at 96: rows 112, no graphs, mark count 140, 3 bytes of bits at 148.
  refused("segments", "number of marks", put(140, uint64_t{8}));
  refused("segments", "number of marks", put(148, uint8_t{0xFF}));
  // Row 19 becomes row 20 of 20: the number of bits stays right.
  refused("segments", "row that does not exist", put(150, uint8_t{0x10}));
  refused("segments", "stored segment 2 is incomplete", [](Bytes& b) { b.pop_back(); });
  refused("segments", "wrong length", [](Bytes& b) { b.push_back(0); });
  // A wrong count of graphs or marks moves everything behind it, so the reason can differ.
  for (const uint64_t count : {uint64_t{1}, uint64_t{3}, uint64_t{1} << 40, kMax}) refused("segments", "", put(36, count));
  for (const uint64_t count : {uint64_t{0}, uint64_t{2}, uint64_t{4}, uint64_t{1000}}) refused("segments", "", put(76, count));
}

TEST_CASE("a manifest without one of its sections is damaged") {
  OneFile disk(manifest_bytes(sample_manifest()), "MANIFEST");
  const auto reader = must(disk.open(kManifestIdentity));
  CHECK(reader.names() == std::vector<std::string>{"state", "schemas", "segments"});
  for (const std::string& missing : reader.names()) {
    Sections sections;
    for (const std::string& name : reader.names()) {
      if (name != missing) sections.emplace_back(name, must(reader.read(name)));
    }
    expect_damaged(container_bytes(sections, kManifestIdentity), "the section " + missing + " is missing");
  }
}

TEST_CASE("random changes of a manifest with right checksums give damage or a valid manifest") {
  const Bytes good = manifest_bytes(sample_manifest());
  const Layout l = layout_of(good);
  const uint64_t seed = seed_or(23);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  uint64_t opened = 0;
  uint64_t refused = 0;
  for (uint64_t run = 0; run < seeds(5000); ++run) {
    CAPTURE(run);
    Bytes bad = good;
    for (uint64_t changes = 1 + random() % 3; changes > 0; --changes) {
      const uint64_t at = kHeader + random() % (l.footer_at - kHeader);
      bad[at] = random() % 2 == 0 ? static_cast<uint8_t>(random()) : static_cast<uint8_t>(random() % 2 * 0xFF);
    }
    repair(bad, l);
    if (bad == good) continue;
    const auto manifest = read_bytes(bad);
    ++(manifest.ok() ? opened : refused);
    if (manifest.ok()) {
      REQUIRE_OK(check_manifest(manifest.value()));
    } else {
      check_refused_by_a_rule(manifest.status());
    }
  }
  CHECK(opened > seeds(5000) / 50);
  CHECK(refused > seeds(5000) / 5);
}
