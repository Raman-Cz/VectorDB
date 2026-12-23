// What the container writes is what it gives back, and names have one spelling.
#include <algorithm>
#include <limits>

#include "store_test_files.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

void check_same(const ContainerReader& reader, const Sections& expected) {
  std::vector<std::string> names;
  for (const auto& [name, bytes] : expected) {
    names.push_back(name);
    CAPTURE(name);
    CHECK(reader.has(name));
    CHECK(must(reader.length(name)) == bytes.size());
    CHECK(must(reader.read(name)) == bytes);
    Bytes mine(bytes.size());
    REQUIRE_OK(reader.read_into(name, mine));
    CHECK(mine == bytes);
  }
  CHECK(reader.names() == names);
  REQUIRE_OK(reader.check_all());
}

void round_trip(const Sections& sections) {
  OneFile file(container_bytes(sections));
  const auto reader = must(file.open());
  check_same(reader, sections);
  CHECK(reader.file_size() == file.fs().content(file.path())->size());
}

}  // namespace

TEST_CASE("a container gives back what was written") {
  round_trip({});
  round_trip({{"a", {}}});
  round_trip({{"a", {}}, {"b", {}}, {"c", pattern(1)}, {"d", {}}});
  round_trip({{std::string(128, 'x'), pattern(63)}, {std::string("\0\xFF\n", 3), pattern(64)}, {"y", pattern(65)}});
}

TEST_CASE("sections of sizes around the chunk size keep their bytes") {
  for (const size_t size : {65535U, 65536U, 65537U, 65536U - 64, 65536U + 64, 5 * 65536U + 7}) {
    CAPTURE(size);
    round_trip({{"only", pattern(size)}});
    round_trip({{"before", pattern(100)}, {"middle", pattern(size, 2)}, {"after", pattern(200, 3)}});
  }
}

TEST_CASE("small and large pieces give the same file") {
  const Bytes all = pattern(3 * 65536 + 1234);
  const Bytes whole = container_bytes({{"head", pattern(10)}, {"data", all}});
  for (const size_t piece : {1000U, 65535U, 65536U, 65537U, 200000U}) {
    CAPTURE(piece);
    SimFs fs(1);
    REQUIRE_OK(fs.create_folder("db"));
    ContainerWriter writer(must(fs.create("db/f")), sample_identity());
    REQUIRE_OK(writer.add_section("head", pattern(10)));
    REQUIRE_OK(writer.begin_section("data"));
    for (size_t at = 0; at < all.size(); at += piece) {
      REQUIRE_OK(writer.append(ByteSpan(all).subspan(at, std::min(piece, all.size() - at))));
    }
    REQUIRE_OK(writer.finish());
    CHECK(*fs.content("db/f") == whole);
    CHECK(writer.size() == whole.size());
  }
}

TEST_CASE("a part of a section equals the same part of the whole") {
  const Bytes data = pattern(4 * 65536 + 99);
  OneFile file(container_bytes({{"head", pattern(777)}, {"data", data}, {"end", pattern(5)}}));
  const auto reader = must(file.open());
  std::mt19937_64 random(seed_or(7));
  std::vector<std::pair<uint64_t, uint64_t>> parts = {{0, 0}, {0, data.size()}, {data.size(), 0}, {data.size() - 1, 1}, {65536, 65536}};
  for (int i = 0; i < 200; ++i) {
    const uint64_t offset = random() % (data.size() + 1);
    parts.emplace_back(offset, random() % (data.size() - offset + 1));
  }
  for (const auto& [offset, length] : parts) {
    CAPTURE(offset);
    CAPTURE(length);
    const auto begin = data.begin() + static_cast<std::ptrdiff_t>(offset);
    CHECK(must(reader.read_part("data", offset, length)) == Bytes(begin, begin + static_cast<std::ptrdiff_t>(length)));
  }
}

TEST_CASE("a part outside of its section is refused, also when the sum overflows") {
  OneFile file(container_bytes({{"a", pattern(100)}, {"b", pattern(100)}}));
  const auto reader = must(file.open());
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  CHECK_CODE(reader.read_part("a", 0, 101).status(), Code::kInvalidArgument);
  CHECK_CODE(reader.read_part("a", 101, 0).status(), Code::kInvalidArgument);
  CHECK_CODE(reader.read_part("a", 50, max - 20).status(), Code::kInvalidArgument);
  CHECK_CODE(reader.read_part("a", max, max).status(), Code::kInvalidArgument);
  Bytes small(99);
  Bytes large(101);
  CHECK_CODE(reader.read_into("a", small), Code::kInvalidArgument);
  CHECK_CODE(reader.read_into("a", large), Code::kInvalidArgument);
}

TEST_CASE("a missing section is damage") {
  OneFile file(container_bytes({{"a", pattern(3)}}));
  const auto reader = must(file.open());
  CHECK_FALSE(reader.has("b"));
  CHECK_CODE(reader.length("b").status(), Code::kDamaged);
  CHECK_CODE(reader.read("b").status(), Code::kDamaged);
  CHECK_CODE(reader.read_part("b", 0, 0).status(), Code::kDamaged);
}

TEST_CASE("the writer refuses a broken order of calls and bad names, and then never finishes") {
  const auto refused = [](auto&& calls) {
    SimFs fs(1);
    REQUIRE_OK(fs.create_folder("db"));
    ContainerWriter writer(must(fs.create("db/f")), sample_identity());
    CHECK_CODE(calls(writer), Code::kInvalidArgument);
    CHECK_CODE(writer.add_section("fine", pattern(1)), Code::kInvalidArgument);
    CHECK_CODE(writer.finish(), Code::kInvalidArgument);
    CHECK_FALSE(ContainerReader::open(must(fs.open_read("db/f")), sample_identity()).ok());
  };
  refused([](ContainerWriter& w) { return w.append(pattern(1)); });
  refused([](ContainerWriter& w) { return w.begin_section(""); });
  refused([](ContainerWriter& w) { return w.begin_section(std::string(129, 'x')); });
  refused([](ContainerWriter& w) {
    REQUIRE_OK(w.add_section("a", pattern(1)));
    return w.begin_section("a");
  });
  refused([](ContainerWriter& w) {
    for (uint64_t i = 0; i < kMaxSections; ++i) REQUIRE_OK(w.begin_section(std::to_string(i)));
    return w.begin_section("one too many");
  });
}

TEST_CASE("nothing can be added after the end was written") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  ContainerWriter writer(must(fs.create("db/f")), sample_identity());
  REQUIRE_OK(writer.add_section("a", pattern(1)));
  REQUIRE_OK(writer.finish());
  const Bytes before = *fs.content("db/f");
  CHECK_CODE(writer.append(pattern(1)), Code::kInvalidArgument);
  CHECK_CODE(writer.begin_section("b"), Code::kInvalidArgument);
  CHECK_CODE(writer.finish(), Code::kInvalidArgument);
  CHECK(*fs.content("db/f") == before);
}

TEST_CASE("the largest number of sections works") {
  Sections sections;
  for (uint64_t i = 0; i < kMaxSections; ++i) sections.emplace_back("section " + std::to_string(i), pattern(i % 3));
  OneFile file(container_bytes(sections));
  const auto reader = must(file.open());
  CHECK(reader.names().size() == kMaxSections);
  CHECK(must(reader.read("section 4094")) == pattern(4094 % 3));
  REQUIRE_OK(reader.check_all());
}

TEST_CASE("file names go to numbers and back") {
  CHECK(file_name(FileKind::kSegment, 34) == "00000034.seg");
  CHECK(file_name(FileKind::kGraph, 35) == "00000035.graph");
  CHECK(file_name(FileKind::kSegment, 123456789) == "123456789.seg");
  CHECK(file_name(FileKind::kManifest, 0) == "MANIFEST");
  for (const uint64_t number : {uint64_t{1}, uint64_t{99999999}, uint64_t{100000000}, std::numeric_limits<uint64_t>::max()}) {
    for (const FileKind kind : {FileKind::kSegment, FileKind::kGraph}) {
      const ParsedName back = parse_name(file_name(kind, number));
      CHECK(back.kind == kind);
      CHECK(back.number == number);
    }
  }
}

TEST_CASE("a name that is not exactly ours gives number 0") {
  const std::vector<std::string> names = {
      "", ".", ".seg", "seg", "34.seg", "0000034.seg", "000000034.seg", "00000000.seg", "+0000034.seg", "-0000034.seg",
      " 0000034.seg", "00000034.seg ", "00000034 .seg", "00000034.seg.tmp", "00000034.SEG", "00000034.se", "00000034.segs",
      "00000034.wal", "00000034", "00000034.", "0000003a.seg", "0x000034.seg", "00000034.graphs", "00000034.seg.graph",
      "18446744073709551616.seg", "99999999999999999999.seg", "118446744073709551615.seg", "000000000000000000000000034.seg",
      "a00000034.seg", "db/00000034.seg", "MANIFEST", "MANIFEST.tmp", "LOCK", "1e000034.seg", "00000034\n.seg",
      std::string("00000034.seg\0", 13), std::string("00000034\0.seg", 13), "\xD9\xA1\xD9\xA1\xD9\xA1\xD9\xA1.seg"};
  for (const std::string& name : names) {
    CAPTURE(name);
    CHECK(parse_name(name).number == 0);
  }
}
