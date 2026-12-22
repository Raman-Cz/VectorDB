// Words of tricky texts. An independent reviewer wrote the expectations from docs/DESIGN.md section 10
// and text.h, before he read any .cpp file. Keep them independent.
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>

#include "test_util.h"
#include "text/text.h"

namespace {

using namespace vw;
using namespace vw::text;
using Words = std::vector<std::string>;
using Rng = std::mt19937_64;
size_t pick(Rng& r, size_t n) { return static_cast<size_t>(r() % n); }

}  // namespace

TEST_CASE("review: words of tricky texts") {
  const auto check = [](std::string_view text, const Words& want) {
    CAPTURE(text);
    CHECK(words_of(text) == want);
  };
  check("", {});
  check("  !? ", {});
  check("Error E1234, code 404.", {"error", "e1234", "code", "404"});
  check("a_b-c.d'e", {"a", "b", "c", "d", "e"});
  check("É e\xCC\x81 E\xCC\x81", {"é", "e\xCC\x81", "e\xCC\x81"});  // both Unicode forms
  check("\xC8\xBA", {"\xE2\xB1\xA5"});                              // 2 bytes become 3
  check("\xE1\xBA\x9E", {"ß"});                                     // 3 bytes become 2
  check("\xE2\x84\xAA", {"k"});                                     // Kelvin sign, 3 become 1
  check("\xCC\x81 abc", {"abc"});                                   // starts with a mark
  check("x \xCC\x81" "abc", {"x", "abc"});                          // mark on a space
  check("x²", {"x"});
  check("½ Ⅷ ①", {});
  check("٣٤", {"٣٤"});  // Arabic digits
  check("中", {"中"});
  check("中国", {"中国"});
  check("中国人", {"中国", "国人"});
  check("abc中国x", {"abc", "中国", "x"});
  check("2026年", {"2026", "年"});
  check("中 国", {"中", "国"});
  check("한국어", {"한국", "국어"});
  check("カタカナ", {"カタ", "タカ", "カナ"});
  check("か\xE3\x82\x99き", {"か\xE3\x82\x99き"});  // a mark on the first of two
  check("สวัสดีครับ", {"สวัสดีครับ"});                  // no spaces, no split
  check(std::string_view("a\0b", 3), {"a", "b"});
  check("naïve café", {"naïve", "café"});
  check("ΟΔΟΣ", {"οδοσ"});  // simple mapping, no final sigma
}

TEST_CASE("review: long words are cut after a whole character of the lower-case word") {
  CHECK(words_of(std::string(128, 'A')) == Words{std::string(128, 'a')});
  CHECK(words_of(std::string(129, 'A')) == Words{std::string(128, 'a')});
  CHECK(words_of(std::string(127, 'a') + "é") == Words{std::string(127, 'a')});
  CHECK(words_of(std::string(126, 'a') + "é") == Words{std::string(126, 'a') + "é"});
  CHECK(words_of(std::string(127, 'a') + "éb") == Words{std::string(127, 'a')});  // the rest is dropped, also the b
  CHECK(words_of(std::string(500, 'a') + " b") == Words{std::string(128, 'a'), "b"});
  std::string grows, lower;
  for (int i = 0; i < 60; ++i) grows += "\xC8\xBA";  // 120 bytes become 180
  for (int i = 0; i < 42; ++i) lower += "\xE2\xB1\xA5";
  CHECK(words_of(grows) == Words{lower});
  std::string marks = "a";
  for (int i = 0; i < 1000; ++i) marks += "\xCC\x81";
  REQUIRE(words_of(marks).size() == 1);
  CHECK(words_of(marks)[0].size() == 127);
  std::string pair = "中";
  for (int i = 0; i < 1000; ++i) pair += "\xCC\x81";
  for (const auto& w : words_of(pair + "国人")) CHECK(w.size() <= kMaxWordBytes);
}

TEST_CASE("review: valid_utf8 on the edges") {
  for (const std::string ok : {"", "a", "\x7F", "\xC2\x80", "\xDF\xBF", "\xE0\xA0\x80", "\xED\x9F\xBF", "\xEE\x80\x80", "\xEF\xBF\xBF",
                               "\xF0\x90\x80\x80", "\xF4\x8F\xBF\xBF"}) {
    CHECK(valid_utf8(ok));
    for (size_t cut = 1; cut < ok.size(); ++cut) CHECK_FALSE(valid_utf8(ok.substr(0, cut)));
  }
  for (const std::string bad : {"\x80", "\xBF", "\xC0\x80", "\xC1\xBF", "\xE0\x9F\xBF", "\xED\xA0\x80", "\xED\xBF\xBF", "\xF0\x8F\xBF\xBF",
                                "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xF8\x88\x80\x80\x80", "\xFE", "\xFF", "\xC2\x41", "\xE1\x80\x41",
                                "\xF1\x80\x80\x41", "\xE1\x41\x80"}) {
    CHECK_FALSE(valid_utf8(bad));
    CHECK_FALSE(valid_utf8("abc" + bad));
    CHECK_FALSE(valid_utf8(bad + "abc"));
  }
}

TEST_CASE("review: count_words is sorted, distinct and complete") {
  Rng r(test::seed_or(1));
  for (int round = 0; round < 300; ++round) {
    std::string text;
    for (size_t n = pick(r, 60); n > 0; --n) text += std::string(1, static_cast<char>('a' + pick(r, 4))) + (pick(r, 2) == 0 ? " " : "中");
    std::map<std::string, uint32_t> want;
    for (const auto& w : words_of(text)) ++want[w];
    const Counted got = count_words(text);
    REQUIRE(got.words.size() == want.size());
    uint32_t sum = 0;
    auto at = want.begin();
    for (const auto& [word, count] : got.words) {
      REQUIRE(word == at->first);
      REQUIRE(count == at->second);
      sum += count;
      ++at;
    }
    REQUIRE(sum == got.length);
  }
}

TEST_CASE("review: the table holds rarely used blocks and the characters of Unicode 15.0") {
  CHECK(words_of("ｶﾀｶﾅ") == Words{"ｶﾀ", "ﾀｶ", "ｶﾅ"});                     // half width Katakana
  CHECK(words_of("\u3400\u3401\u3402") == Words{"\u3400\u3401", "\u3401\u3402"});  // extension A
  CHECK(words_of("\uF900\uF901\uF902").size() == 2);                      // compatibility ideographs
  CHECK(words_of("\u1100\u1101\u1102").size() == 2);                      // Hangul Jamo
  CHECK(words_of("\U0001DF25") == Words{"\U0001DF25"});                   // a letter since 15.0
  CHECK(words_of("\U00031350\U00031351\U00031352").size() == 2);          // extension H, since 15.0
  CHECK(words_of("\U0002EBF0").empty());                                  // extension I, since 15.1
}

TEST_CASE("review: a text without spaces outside CJK keeps only its first 128 bytes") {
  // Thai writes no spaces between words. This shows what happens; no document promises more.
  const std::string thai = "ประเทศไทยมีอาหารอร่อยมากมายและผู้คนเป็นมิตรกับนักท่องเที่ยวเสมอมา";
  const Words words = words_of(thai);
  MESSAGE("Thai text of ", thai.size(), " bytes gives ", words.size(), " word of ", words.at(0).size(), " bytes");
  CHECK(words.size() == 1);
}

// Prints words for texts from a file, so that a Python program can compare them with its own
// tokenizer. Lines are hex. Skipped without VW_WORDS_IN.
TEST_CASE("review: words for the comparison with Python") {
  const char* in = std::getenv("VW_WORDS_IN");
  const char* out = std::getenv("VW_WORDS_OUT");
  if (in == nullptr || out == nullptr) return;
  std::ifstream source(in);
  std::ofstream target(out);
  std::string line;
  while (std::getline(source, line)) {
    std::string text;
    for (size_t i = 0; i + 1 < line.size(); i += 2) text.push_back(static_cast<char>(std::stoi(line.substr(i, 2), nullptr, 16)));
    if (!valid_utf8(text)) {
      target << "INVALID\n";
      continue;
    }
    for (const auto& w : words_of(text)) {
      for (const char c : w) target << "0123456789abcdef"[static_cast<uint8_t>(c) >> 4] << "0123456789abcdef"[static_cast<uint8_t>(c) & 15];
      target << ' ';
    }
    target << '\n';
  }
}
