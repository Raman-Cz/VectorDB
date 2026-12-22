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

TEST_CASE("the table is the one of Unicode 15.0") {
  // If this fails because of a new table, stored words of old segments no longer match new queries.
  // Then the segment files need a new format version.
  CHECK(std::string_view(table::kUnicodeVersion) == "15.0.0");
  CHECK(kind_of(0x1DF25) == table::Kind::kLetter);   // new in 15.0
  CHECK(kind_of(0x1E4D0) == table::Kind::kLetter);   // new in 15.0
  CHECK(kind_of(0x2EBF0) == table::Kind::kOther);    // new in 15.1
}

TEST_CASE("each block of Chinese, Japanese and Korean writing gives pairs") {
  // The first three letters of each block or part of a block. Letters outside these blocks would
  // give one word of three characters.
  for (const std::string text : {"\u1100\u1101\u1102", "\u3005\u3006\u3007", "\u3031\u3032\u3033", "\u303B\u303C\u303B",
                                 "\u3041\u3042\u3043", "\u30A1\u30A2\u30A3", "\u3105\u3106\u3107", "\u3131\u3132\u3133",
                                 "\u31A0\u31A1\u31A2", "\u31F0\u31F1\u31F2", "\u3400\u3401\u3402", "\u4E00\u4E01\u4E02",
                                 "\uA960\uA961\uA962", "\uAC00\uAC01\uAC02", "\uD7B0\uD7B1\uD7B2", "\uF900\uF901\uF902",
                                 "\uFF66\uFF67\uFF68", "\uFFA1\uFFA2\uFFA3", "\U0001AFF0\U0001AFF1\U0001AFF2",
                                 "\U0001B000\U0001B001\U0001B002", "\U0001B150\U0001B151\U0001B152",
                                 "\U00020000\U00020001\U00020002", "\U0002F800\U0002F801\U0002F802",
                                 "\U00030000\U00030001\U00030002", "\U00031350\U00031351\U00031352"}) {
    CAPTURE(text);
    const size_t size = text.size() / 3;  // of one character
    CHECK(words_of(text) == Words{text.substr(0, 2 * size), text.substr(size)});
  }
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

TEST_CASE("a zero-width joiner or non-joiner changes no word") {
  const std::string joiner = "\u200D";
  const std::string non_joiner = "\u200C";
  // Hindi: the joiner asks for a half form. Persian: the non-joiner keeps two letters apart.
  CHECK(words_of("क्" + joiner + "षमा करें") == Words{"क्षमा", "करें"});
  CHECK(words_of("می" + non_joiner + "خواهم بروم") == Words{"میخواهم", "بروم"});
  CHECK(words_of("a" + joiner + " " + non_joiner + "b" + joiner) == Words{"a", "b"});
  CHECK(words_of("東" + joiner + "京" + non_joiner + "都") == Words{"東京", "京都"});
  CHECK(words_of("👩" + joiner + "💻").empty());
  CHECK(words_of(joiner + non_joiner).empty());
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
