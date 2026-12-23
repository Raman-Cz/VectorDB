// What write_segment stored is what SegmentReader returns, and content that breaks a rule is refused.
#include <cmath>
#include <limits>

#include "store_test_segments.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

void round_trip(const SegmentContent& content) {
  OneFile disk(segment_bytes(content));
  const auto reader = must(open_sample(disk.fs()));
  check_same_content(*reader, content);
  REQUIRE_OK(reader->check_all());
  CHECK(reader->file_size() == disk.fs().content(disk.path())->size());
  reader->close_file();  // now each call opens the file for itself
  check_same_content(*reader, content);
  REQUIRE_OK(reader->check_all());
}

SegmentContent rows_with_ids(const std::vector<std::string>& ids) {
  SegmentContent c;
  c.ids = ids;
  c.metadata.resize(ids.size());
  return c;
}

void expect_refused(const SegmentContent& content, const std::string& words) {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  const auto result = write_sample(fs, content);
  CHECK_CODE(result.status(), Code::kInvalidArgument);
  CHECK_MESSAGE(result.status().message().find(words) != std::string::npos, result.status().message());
  CHECK(must(fs.list("db")).empty());
}

}  // namespace

TEST_CASE("segments with 0, 1 and many rows come back as they were") {
  round_trip({});
  for (const uint32_t rows : {0U, 1U, 2U, 3U, 7U, 8U, 9U, 63U, 64U, 65U, 1000U, 5000U}) {
    CAPTURE(rows);
    round_trip(sample_content(rows));
  }
}

TEST_CASE("ids with every byte value, an empty id and long ids are found") {
  std::vector<std::string> ids = {"", std::string(1, '\0'), std::string(2, '\0'), std::string(100000, 'x')};
  for (int byte = 1; byte < 256; ++byte) ids.emplace_back(1, static_cast<char>(byte));
  std::string all;
  for (int byte = 0; byte < 256; ++byte) all.push_back(static_cast<char>(byte));
  ids.push_back(all);
  const SegmentContent content = rows_with_ids(ids);
  round_trip(content);
  OneFile disk(segment_bytes(content));
  const auto reader = must(open_sample(disk.fs()));
  CHECK_FALSE(reader->find("xx").has_value());
  CHECK_FALSE(reader->find(std::string(3, '\0')).has_value());
  CHECK_FALSE(reader->find(std::string(99999, 'x')).has_value());
}

TEST_CASE("the key only spreads the ids, so a segment opens with any key") {
  const SegmentContent content = sample_content(200);
  OneFile disk(segment_bytes(content));
  HashKey other = kKey;
  other[0] ^= 1;
  check_same_content(*must(open_sample(disk.fs(), other)), content);
}

TEST_CASE("an empty text and no text are two different things") {
  SegmentContent c = rows_with_ids({"a", "b", "c", "d"});
  c.texts[5] = {"", std::nullopt, "words", ""};
  round_trip(c);
  OneFile disk(segment_bytes(c));
  const auto reader = must(open_sample(disk.fs()));
  CHECK(must(reader->text(5, 0)) == std::optional<std::string>(""));
  CHECK(must(reader->text(5, 1)) == std::nullopt);
  CHECK(must(reader->text(6, 0)) == std::nullopt);  // a field that this segment does not have
  CHECK_CODE(reader->text(5, 4).status(), Code::kInvalidArgument);
  CHECK_CODE(reader->text(6, 4).status(), Code::kInvalidArgument);
}

TEST_CASE("after close_file, a missing or another file is damage, and a wrong row is refused") {
  const SegmentContent content = sample_content(30);
  OneFile disk(segment_bytes(content));
  const auto reader = must(open_sample(disk.fs()));
  auto opened_before = must(reader->open_texts());
  reader->close_file();
  CHECK_CODE(reader->text(2, 30).status(), Code::kInvalidArgument);
  CHECK_CODE(opened_before.text(2, 30).status(), Code::kInvalidArgument);
  CHECK(must(reader->text(3, 0)) == std::nullopt);  // no such field
  const std::string path = "db/00000034.seg";
  REQUIRE_OK(disk.fs().remove(path));
  const auto all_calls = [&] {
    return std::vector<Status>{reader->text(2, 0).status(), reader->extra("codes.1").status(), reader->check_all()};
  };
  for (const Status& status : all_calls()) CHECK_CODE(status, Code::kDamaged);
  CHECK_CODE(reader->open_texts().status(), Code::kDamaged);
  CHECK(must(opened_before.text(2, 0)) == content.texts.at(2)[0]);  // it still has the file
  must(write_sample(disk.fs(), sample_content(30, 2)));
  for (const Status& status : all_calls()) CHECK_CODE(status, Code::kDamaged);
}

TEST_CASE("texts and vectors larger than several chunks keep their bytes") {
  SegmentContent c = rows_with_ids({"a", "b", "c"});
  c.texts[1] = {std::string(200000, 'p'), std::string(65536, 'q'), std::string(65537, 'r')};
  VectorColumn column{40001, {}, {}};
  for (uint32_t i = 0; i < 3 * 40001; ++i) column.data.push_back(static_cast<float>(i));
  c.vectors[1] = column;
  c.extra["graph"] = pattern(300001);
  round_trip(c);
}

TEST_CASE("numbers of a section above 4 MiB keep their places") {  // written by the reviewer
  SegmentContent c;
  c.ids = {"a", "b"};
  c.metadata.resize(2);
  std::vector<float> data(2'200'000);
  for (uint32_t i = 0; i < 2'200'000; ++i) data[i] = static_cast<float>(i);
  c.vectors[1] = {1'100'000, {}, std::move(data)};
  OneFile disk(segment_bytes(c));
  check_same_content(*must(open_sample(disk.fs())), c);
}

TEST_CASE("unusual floats keep their bits") {
  SegmentContent c = rows_with_ids({"a"});
  using Limits = std::numeric_limits<float>;
  c.vectors[7] = {6, {}, {Limits::max(), -Limits::max(), Limits::denorm_min(), -0.0F, std::nextafter(1.0F, 2.0F), Limits::quiet_NaN()}};
  round_trip(c);
}

TEST_CASE("slot_of finds exactly the rows that have a vector") {
  SegmentContent c = rows_with_ids({"a", "b", "c", "d", "e"});
  c.vectors[1] = {1, {1, 2, 4}, {10, 20, 40}};
  c.vectors[2] = {1, {}, {0, 1, 2, 3, 4}};
  OneFile disk(segment_bytes(c));
  const auto reader = must(open_sample(disk.fs()));
  const VectorColumn& some = *reader->vectors(1);
  const std::vector<std::optional<uint32_t>> expected = {std::nullopt, 0, 1, std::nullopt, 2, std::nullopt};
  for (uint32_t row = 0; row < expected.size(); ++row) CHECK(reader->slot_of(some, row) == expected[row]);
  const VectorColumn& all = *reader->vectors(2);
  for (uint32_t row = 0; row < 5; ++row) CHECK(reader->slot_of(all, row) == row);
  CHECK(reader->slot_of(all, 5) == std::nullopt);
  CHECK(reader->vectors(3) == nullptr);
}

TEST_CASE("index bytes are found by name, and a missing name is damage") {
  OneFile disk(segment_bytes(sample_content(3)));
  const auto reader = must(open_sample(disk.fs()));
  CHECK(reader->has_extra("codes.1"));
  CHECK_FALSE(reader->has_extra("codes.2"));
  CHECK_FALSE(reader->has_extra("ids.bytes"));  // our own sections are not index bytes
  CHECK_CODE(reader->extra("codes.2").status(), Code::kDamaged);
}

TEST_CASE("the file holds field numbers and no other names") {
  SegmentContent c = sample_content(4);
  OneFile disk(segment_bytes(c));
  const auto reader = must(disk.open());
  const std::vector<std::string> expected = {
      "rows", "ids.starts", "ids.bytes", "metadata.starts", "metadata.bytes", "text.2.starts", "text.2.present",
      "text.2.bytes", "text.9.starts", "text.9.present", "text.9.bytes", "vectors.1.rows", "vectors.1.data", "vectors.4.rows",
      "vectors.4.data", "extra.codes.1", "extra.empty"};
  CHECK(reader.names() == expected);
}

TEST_CASE("memory_bytes counts what the segment holds in memory, without the texts") {
  SegmentContent c = rows_with_ids({"a", "b", "c", "d"});
  c.texts[1] = {std::string(100000, 'x'), "", "", ""};
  c.vectors[1] = {2, {0, 3}, {1, 2, 3, 4}};
  OneFile disk(segment_bytes(c));
  // Two lists of starts, 4 id bytes, 8 places of the id table, one list of text starts, one word of bits,
  // 2 rows, 4 floats.
  CHECK(must(open_sample(disk.fs()))->memory_bytes() == 40 + 4 + 32 + 40 + 40 + 8 + 8 + 16);
}

TEST_CASE("content that breaks a rule is refused before a file exists") {
  const SegmentContent good = sample_content(6);
  const auto refused = [&](const std::string& words, const std::function<void(SegmentContent&)>& change) {
    CAPTURE(words);
    SegmentContent bad = good;
    change(bad);
    expect_refused(bad, words);
  };
  refused("metadata", [](SegmentContent& c) { c.metadata.pop_back(); });
  refused("metadata", [](SegmentContent& c) { c.ids.pop_back(); });
  refused("text field 2", [](SegmentContent& c) { c.texts[2].pop_back(); });
  refused("text field 3", [](SegmentContent& c) { c.texts[3]; });
  refused("the same id", [](SegmentContent& c) { c.ids[5] = c.ids[0]; });
  refused("the same id", [](SegmentContent& c) { c.ids[2] = c.ids[3] = ""; });
  refused("dimension 0", [](SegmentContent& c) { c.vectors[1] = {}; });
  refused("vector field 1", [](SegmentContent& c) { c.vectors[1].data.pop_back(); });
  refused("vector field 1", [](SegmentContent& c) { c.vectors[1].data.clear(); });
  refused("vector field 4", [](SegmentContent& c) { c.vectors[4].data.push_back(1); });
  refused("vector field 4", [](SegmentContent& c) { c.vectors[4].dim = 0xFFFFFFFF; });
  refused("do not rise", [](SegmentContent& c) { c.vectors[4].rows = {1, 1, 5}; });
  refused("do not rise", [](SegmentContent& c) { c.vectors[4].rows = {3, 1, 5}; });
  refused("does not exist", [](SegmentContent& c) { c.vectors[4].rows = {1, 3, 6}; });
  refused("must be empty", [](SegmentContent& c) { c.vectors[4] = {1, {0, 1, 2, 3, 4, 5}, {0, 1, 2, 3, 4, 5}}; });
  refused("1 to 122", [](SegmentContent& c) { c.extra[""] = {}; });
  refused("1 to 122", [](SegmentContent& c) { c.extra[std::string(123, 'x')] = {}; });
  refused("too many fields", [](SegmentContent& c) {
    for (int i = 0; i < 4096; ++i) c.extra[std::to_string(i)] = {};
  });
}

TEST_CASE("the largest number of sections and the longest name of index bytes work") {
  SegmentContent c = rows_with_ids({"a"});  // 5 sections: rows, and starts and bytes of ids and metadata
  c.extra[std::string(122, 'x')] = pattern(9);
  for (int i = 0; c.extra.size() < 4096 - 5; ++i) c.extra[std::to_string(i)] = {};
  round_trip(c);
  c.extra["one more"] = {};
  expect_refused(c, "too many fields");
}

TEST_CASE("file number 0, an existing file and a missing folder are refused") {
  SimFs fs(1);
  CHECK_CODE(write_sample(fs, {}).status(), Code::kNotFound);
  REQUIRE_OK(fs.create_folder("db"));
  CHECK_CODE(write_segment(fs, "db", id16(1), 0, kKey, {}).status(), Code::kInvalidArgument);
  const uint64_t size = must(write_sample(fs, sample_content(3)));
  CHECK(size == fs.content("db/00000034.seg")->size());
  CHECK_CODE(write_sample(fs, {}).status(), Code::kAlreadyExists);
  check_same_content(*must(open_sample(fs)), sample_content(3));
  CHECK_CODE(SegmentReader::open(fs, "db", id16(1), 35, kKey, std::nullopt).status(), Code::kNotFound);
}
