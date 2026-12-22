// UTF-8 checks and word splitting in several writing systems.
#include <algorithm>
#include <random>

#include "test_util.h"
#include "text/characters.h"
#include "text/text.h"

using namespace vw;
using namespace vw::text;
using Words = std::vector<std::string>;

TEST_CASE("the character tables hold what the script counted") {
  uint32_t letters = 0, marks = 0, digits = 0, cjk = 0, lowered = 0;
  for (uint32_t code = 0; code <= 0x110010; ++code) {
    switch (kind_of(code)) {
      case table::Kind::kLetter: ++letters; break;
      case table::Kind::kMark: ++marks; break;
      case table::Kind::kDigit: ++digits; break;
      case table::Kind::kCjk: ++cjk; break;
      case table::Kind::kOther: break;
    }
    if (lower_of(code) != code) ++lowered;
    REQUIRE(lower_of(lower_of(code)) == lower_of(code));
  }
  CHECK(letters == table::kLetters);
  CHECK(marks == table::kMarks);
  CHECK(digits == table::kDigits);
  CHECK(cjk == table::kCjkCharacters);
  CHECK(lowered == table::kLowered);
  CHECK(kind_of(UINT32_MAX) == table::Kind::kOther);
}

TEST_CASE("valid_utf8 accepts exactly the encodings of all characters") {
  // Encodes with plain arithmetic, apart from the code under test.
  uint32_t accepted = 0;
  for (uint32_t code = 0; code <= 0x10FFFF; ++code) {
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
    const bool surrogate = code >= 0xD800 && code < 0xE000;
    REQUIRE(valid_utf8(text) == !surrogate);
    accepted += surrogate ? 0 : 1;
    if (!surrogate) REQUIRE(character_at(text, 0).code == code);
  }
  CHECK(accepted == 0x110000 - 0x800);
}

TEST_CASE("valid_utf8 refuses wrong bytes") {
  CHECK(valid_utf8(""));
  CHECK(valid_utf8(std::string_view("a\0b", 3)));
  for (std::string_view bad : {"\x80", "\xBF", "\xC0\x80", "\xC1\xBF", "\xE0\x9F\xBF", "\xF0\x8F\xBF\xBF",
                               "\xED\xA0\x80", "\xED\xBF\xBF", "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xFF", "\xFE",
                               "\xC3", "\xE2\x82", "\xF0\x9F\x98", "\xC3(", "\xE2(\xA1", "\xE2\x82(", "a\xC3"}) {
    CHECK_FALSE_MESSAGE(valid_utf8(bad), std::string(bad));
    CHECK_FALSE(valid_utf8(std::string(bad) + "abc"));
  }
  // The number of valid texts of two bytes: 128 * 128 plain pairs and U+0080 to U+07FF.
  uint32_t valid_pairs = 0;
  for (uint32_t pair = 0; pair < 0x10000; ++pair) {
    const std::string text = {static_cast<char>(pair >> 8), static_cast<char>(pair & 0xFF)};
    if (valid_utf8(text)) ++valid_pairs;
  }
  CHECK(valid_pairs == 128 * 128 + 0x800 - 0x80);
}

TEST_CASE("words are lower-case runs of letters, marks and digits") {
  CHECK(words_of("The quick, BROWN fox!") == Words{"the", "quick", "brown", "fox"});
  CHECK(words_of("don't stop_now a-b") == Words{"don", "t", "stop", "now", "a", "b"});
  CHECK(words_of("").empty());
  CHECK(words_of(" \t\n.,;-_()").empty());
}

TEST_CASE("numbers and codes are words") {
  CHECK(words_of("error 404") == Words{"error", "404"});
  CHECK(words_of("Error E1234:") == Words{"error", "e1234"});
  CHECK(words_of("GPT-4 and ISO 27001") == Words{"gpt", "4", "and", "iso", "27001"});
  CHECK(words_of("3.14") == Words{"3", "14"});
  CHECK(words_of("٣٤ ४०४") == Words{"٣٤", "४०४"});
  CHECK(words_of("5 m² ½") == Words{"5", "m"});  // ² and ½ are not decimal digits
}

TEST_CASE("German, Greek and Turkish letters get their simple lower case") {
  CHECK(words_of("Straße ÜBER Äpfel GROẞ") == Words{"straße", "über", "äpfel", "groß"});
  CHECK(words_of("ΟΔΟΣ") == Words{"οδοσ"});  // no special form for the last letter
  CHECK(words_of("İI") == Words{"ii"});
  CHECK(words_of("ДОМ Ǆ") == Words{"дом", "ǆ"});
}

TEST_CASE("vowel signs and accents stay inside their word") {
  CHECK(words_of("किताब पढ़ना, हिन्दी") == Words{"किताब", "पढ़ना", "हिन्दी"});
  CHECK(words_of("مَرْحَبًا بالعالم") == Words{"مَرْحَبًا", "بالعالم"});
  // One character and two characters are different words: there is no normalization.
  CHECK(words_of("CAF\u00C9") == Words{"caf\u00E9"});
  CHECK(words_of("CAFE\u0301") == Words{"cafe\u0301"});
}

TEST_CASE("Chinese, Japanese and Korean runs become pairs of characters") {
  CHECK(words_of("我爱北京") == Words{"我爱", "爱北", "北京"});
  CHECK(words_of("北京。上海") == Words{"北京", "上海"});
  CHECK(words_of("茶") == Words{"茶"});
  CHECK(words_of("東京タワー") == Words{"東京", "京タ", "タワ", "ワー"});
  CHECK(words_of("한국어 검색") == Words{"한국", "국어", "검색"});
  CHECK(words_of("二〇二六") == Words{"二〇", "〇二", "二六"});
  CHECK(words_of("𠀀𠀁a") == Words{"𠀀𠀁", "a"});
}

TEST_CASE("a change between CJK and other letters ends the word") {
  CHECK(words_of("GPT4模型Pro") == Words{"gpt4", "模型", "pro"});
  CHECK(words_of("第3章") == Words{"第", "3", "章"});
}

TEST_CASE("a mark belongs to the character before it") {
  CHECK(words_of("か\u3099き") == Words{"か\u3099き"});  // two characters, one with a separate sound mark
  CHECK(words_of("か\u3099") == Words{"か\u3099"});
  CHECK(words_of("\u0301abc") == Words{"abc"});
}

TEST_CASE("an emoji is not a word, also with marks") {
  CHECK(words_of("I ❤️ you 😀👍🏽") == Words{"i", "you"});
  CHECK(words_of("❤\uFE0F").empty());
  CHECK(words_of("ok😀fine") == Words{"ok", "fine"});
}

TEST_CASE("a long word is cut after a whole character, and the rest is dropped") {
  CHECK(words_of(std::string(128, 'a')) == Words{std::string(128, 'a')});
  CHECK(words_of(std::string(129, 'a') + " b") == Words{std::string(128, 'a'), "b"});
  CHECK(words_of(std::string(127, 'a') + "éb") == Words{std::string(127, 'a')});  // é needs 2 bytes
  CHECK(words_of(std::string(126, 'a') + "éb") == Words{std::string(126, 'a') + "é"});
  std::string marks = "北";
  for (int i = 0; i < 100; ++i) marks += "\u0301";
  const Words cut = words_of(marks + "京");
  REQUIRE(cut.size() == 1);
  CHECK(cut[0].size() == 127);  // 3 bytes, then 62 marks of 2 bytes
}

TEST_CASE("words of random text are never empty, never too long and always valid") {
  const uint64_t seed = test::seed_or(3);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  const std::vector<std::string> pieces = {"a", "Z", "7", "é", "\u0301", "北", "か", "\u3099",
                                           "한", " ", "-", "😀", "ि", "क", "𠀀"};
  for (int round = 0; round < 3000; ++round) {
    std::string text;
    for (uint64_t i = random() % 120; i > 0; --i) text += pieces[random() % (round % 2 == 0 ? pieces.size() : 5)];
    const Words words = words_of(text);
    for (const std::string& word : words) {
      REQUIRE(!word.empty());
      REQUIRE(word.size() <= kMaxWordBytes);
      REQUIRE(valid_utf8(word));
    }
    const Counted counted = count_words(text);
    REQUIRE(counted.length == words.size());
    for (size_t i = 0; i < counted.words.size(); ++i) {
      if (i > 0) REQUIRE(counted.words[i - 1].word < counted.words[i].word);
      REQUIRE(counted.words[i].count == std::count(words.begin(), words.end(), counted.words[i].word));
    }
  }
}

TEST_CASE("text that is not UTF-8 gives some words, but no read outside the text") {
  const uint64_t seed = test::seed_or(5);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  for (int round = 0; round < 20'000; ++round) {
    std::vector<char> bytes(random() % 12);
    for (char& byte : bytes) byte = static_cast<char>(random() | (round % 2 == 0 ? 0x80 : 0));
    for (const std::string& word : words_of({bytes.data(), bytes.size()})) REQUIRE(valid_utf8(word));
  }
}
