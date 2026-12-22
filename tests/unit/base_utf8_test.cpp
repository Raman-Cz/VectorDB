// The UTF-8 rule against the table of RFC 3629, section 4.
#include <string>
#include <vector>

#include "base/utf8.h"
#include "test_util.h"

using namespace vw;

namespace {

// Plain arithmetic, apart from the code under test.
std::string encoded(uint32_t code) {
  std::string text;
  const auto add = [&](uint32_t byte) { text.push_back(static_cast<char>(static_cast<uint8_t>(byte))); };
  if (code < 0x80) {
    add(code);
  } else if (code < 0x800) {
    add(0xC0 + code / 64);
    add(0x80 + code % 64);
  } else if (code < 0x10000) {
    add(0xE0 + code / 4096);
    add(0x80 + code / 64 % 64);
    add(0x80 + code % 64);
  } else {
    add(0xF0 + code / 262144);
    add(0x80 + code / 4096 % 64);
    add(0x80 + code / 64 % 64);
    add(0x80 + code % 64);
  }
  return text;
}

}  // namespace

TEST_CASE("valid_utf8 accepts exactly the encodings of all characters") {
  uint32_t accepted = 0;
  for (uint32_t code = 0; code <= 0x10FFFF; ++code) {
    const std::string text = encoded(code);
    const bool surrogate = code >= 0xD800 && code < 0xE000;
    REQUIRE(valid_utf8(text) == !surrogate);
    if (surrogate) continue;
    ++accepted;
    REQUIRE(utf8_character_at(text, 0).code == code);
    REQUIRE(utf8_character_at(text, 0).bytes == text.size());
  }
  CHECK(accepted == 0x110000 - 0x800);
}

TEST_CASE("the borders of the RFC table are exact") {
  for (std::string_view good : {"\x7F", "\xC2\x80", "\xDF\xBF", "\xE0\xA0\x80", "\xE1\x80\x80", "\xEC\xBF\xBF", "\xED\x80\x80",
                                "\xED\x9F\xBF", "\xEE\x80\x80", "\xEF\xBF\xBF", "\xF0\x90\x80\x80", "\xF1\x80\x80\x80",
                                "\xF3\xBF\xBF\xBF", "\xF4\x80\x80\x80", "\xF4\x8F\xBF\xBF"}) {
    CHECK(valid_utf8(good));
    for (size_t cut = 1; cut < good.size(); ++cut) CHECK_FALSE(valid_utf8(good.substr(0, cut)));
  }
  for (std::string_view bad : {"\x80", "\xBF", "\xC0\x80", "\xC0\xBF", "\xC1\xBF",          // never a first byte
                               "\xE0\x80\x80", "\xE0\x9F\xBF", "\xF0\x80\x80\x80", "\xF0\x8F\xBF\xBF",  // overlong
                               "\xED\xA0\x80", "\xED\xBF\xBF",                              // surrogates
                               "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xF6\x80\x80\x80", "\xF7\xBF\xBF\xBF",
                               "\xF8\x88\x80\x80\x80", "\xFE", "\xFF",                      // above U+10FFFF
                               "\xC3(", "\xE2(\xA1", "\xE2\x82(", "\xF1\x80\x80(", "\xF1\x80(\x80", "\xC2\xC2"}) {
    CAPTURE(std::string(bad));
    CHECK_FALSE(valid_utf8(bad));
    CHECK_FALSE(valid_utf8(std::string(bad) + "abc"));
    CHECK_FALSE(valid_utf8("abc" + std::string(bad)));
    CHECK(utf8_character_at(bad, 0).bytes == 0);
  }
  CHECK(valid_utf8(""));
  CHECK(valid_utf8(std::string_view("a\0b", 3)));
}

TEST_CASE("every text of two bytes is judged like in the RFC table") {
  uint32_t valid_pairs = 0;
  for (uint32_t pair = 0; pair < 0x10000; ++pair) {
    const std::string text = {static_cast<char>(pair >> 8), static_cast<char>(pair & 0xFF)};
    if (valid_utf8(text)) ++valid_pairs;
  }
  CHECK(valid_pairs == 128 * 128 + 0x800 - 0x80);  // two plain characters, or U+0080 to U+07FF
}

TEST_CASE("a prefix never ends inside a character") {
  const std::string text = "aé北😀";  // 1, 2, 3 and 4 bytes
  const std::vector<size_t> sizes = {0, 1, 1, 3, 3, 3, 6, 6, 6, 6, 10, 10};
  for (size_t limit = 0; limit < sizes.size(); ++limit) {
    CHECK(utf8_prefix(text, limit).size() == sizes[limit]);
    CHECK(valid_utf8(utf8_prefix(text, limit)));
  }
  CHECK(utf8_prefix("", 0).empty());
}
