#include <cstdlib>
#include <random>
#include <unordered_map>

#include "base/budget.h"
#include "base/checksum.h"
#include "base/plant.h"
#include "test_util.h"

using namespace vw;
using vw::test::bytes_of;

TEST_CASE("crc32c matches the published values") {
  CHECK(crc32c(bytes_of("123456789")) == 0xE3069283U);
  CHECK(crc32c(Bytes(32, 0x00)) == 0x8A9136AAU);
  CHECK(crc32c(Bytes(32, 0xFF)) == 0x62A8AB43U);
  CHECK(crc32c({}) == 0U);
}

TEST_CASE("the fast crc32c equals the portable one, whole or in pieces") {
  std::mt19937_64 random(test::seed_or(1));
  for (size_t size = 0; size < 300; ++size) {
    Bytes data(size);
    for (uint8_t& b : data) b = static_cast<uint8_t>(random());
    const uint32_t whole = crc32c(data);
    CHECK(whole == crc32c_portable(data));
    const size_t cut = size == 0 ? 0 : random() % size;
    const ByteSpan span(data);
    CHECK(whole == crc32c(span.subspan(cut), crc32c(span.first(cut))));
  }
}

TEST_CASE("siphash matches the values of its authors") {
  HashKey key{};
  for (size_t i = 0; i < key.size(); ++i) key[i] = static_cast<uint8_t>(i);
  Bytes input;
  CHECK(siphash(input, key) == 0x726fdb47dd0e0e31ULL);
  for (uint8_t i = 0; i < 15; ++i) input.push_back(i);
  CHECK(siphash(input, key) == 0xa129ca6149be45e5ULL);
}

TEST_CASE("values survive a round trip through bytes") {
  ByteWriter w;
  w.put(uint8_t{7});
  w.put(int64_t{-5});
  w.put(1.5F);
  w.put_string("hello");
  const std::vector<uint64_t> numbers = {0, 1, 127, 128, 300, 1ULL << 32, UINT64_MAX};
  for (uint64_t n : numbers) w.put_varint(n);
  w.pad_to(64);
  CHECK(w.size() == 64);
  ByteReader r(w.span());
  CHECK(r.get<uint8_t>() == 7);
  CHECK(r.get<int64_t>() == -5);
  CHECK(r.get<float>() == 1.5F);
  CHECK(r.get_string(100) == "hello");
  for (uint64_t n : numbers) CHECK(r.get_varint() == n);
  CHECK(r.ok());
}

TEST_CASE("a reader never passes the end, and stays failed") {
  const Bytes three = {1, 2, 3};
  ByteReader r(three);
  CHECK(r.get<uint32_t>() == 0);
  CHECK_FALSE(r.ok());
  CHECK(r.get<uint8_t>() == 0);
  CHECK(r.remaining() == 0);
}

TEST_CASE("a damaged length cannot cause a large read") {
  ByteWriter w;
  w.put(uint32_t{0xFFFFFFFF});
  w.put(uint8_t{1});
  ByteReader r(w.span());
  CHECK(r.get_string(UINT64_MAX).empty());
  CHECK_FALSE(r.ok());
  ByteWriter counts;
  counts.put(uint64_t{1} << 61);
  counts.put(uint64_t{0});
  ByteReader c(counts.span());
  CHECK(c.get_count(8) == 0);
  CHECK_FALSE(c.ok());
}

TEST_CASE("a number that does not fit into 64 bits is refused") {
  Bytes too_long(10, 0xFF);
  too_long.push_back(0x01);
  ByteReader r(too_long);
  CHECK(r.get_varint() == 0);
  CHECK_FALSE(r.ok());
}

TEST_CASE("the memory budget refuses what does not fit and gives bytes back") {
  MemoryBudget budget(100);
  {
    Reservation a = test::must(budget.reserve(60));
    CHECK(budget.used() == 60);
    CHECK_CODE(budget.reserve(41).status(), Code::kResourceExhausted);
    CHECK_CODE(budget.reserve(30, 20).status(), Code::kResourceExhausted);
    Reservation b = test::must(budget.reserve(30, 10));
    a.merge(std::move(b));
    CHECK(a.bytes() == 90);
    CHECK(budget.used() == 90);
    Reservation forced = budget.force(50);
    CHECK(budget.used() == 140);
    CHECK_CODE(budget.reserve(1).status(), Code::kResourceExhausted);
  }
  CHECK(budget.used() == 0);
}

TEST_CASE("only the selected planted bug is on") {
  hooks::set_plant("a");
  CHECK(hooks::plant_is_on("a"));
  CHECK_FALSE(hooks::plant_is_on("b"));
  hooks::set_plant("");
  CHECK_FALSE(hooks::plant_is_on("a"));
  // tools/planted_bugs.sh has chosen one for the tests that follow.
  const char* chosen = std::getenv("VW_PLANT");
  hooks::set_plant(chosen == nullptr ? "" : chosen);
}

TEST_CASE("strings can be keys of a hash map in every build") {
  // This did not link with the clang from Homebrew before the build files chose its C++ library.
  const std::unordered_map<std::string, int> map{{"a", 1}, {"b", 2}};
  CHECK(map.at("b") == 2);
}
