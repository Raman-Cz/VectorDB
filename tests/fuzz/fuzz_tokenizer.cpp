// Target "tokenizer": any bytes as a text.
// text.h does not promise that a text can be cut at any place. It does promise the shape of a word
// and that a joiner changes nothing, and a space ends every word. So these are checked:
// - a word is valid UTF-8 of 1 to 128 bytes, and is its own only word;
// - two texts with a space between them give the words of the first, then those of the second;
// - a zero-width joiner anywhere changes nothing;
// - a mark belongs to the letter before it, so it starts no new word;
// - count_words() counts exactly the words of words_of().
#include <map>
#include <string>

#include "base/bytes.h"
#include "base/check.h"
#include "base/utf8.h"
#include "text/text.h"

using namespace vw;

namespace {

using Words = std::vector<std::string>;

// Every byte string becomes valid UTF-8: a byte that does not fit becomes a question mark.
std::string make_valid(std::string text) {
  for (size_t at = 0; at < text.size();) {
    size_t length = 1;
    while (length <= 4 && at + length <= text.size() && !valid_utf8(std::string_view(text).substr(at, length))) ++length;
    if (length > 4 || at + length > text.size()) {
      text[at] = '?';
      length = 1;
    }
    at += length;
  }
  return text;
}
bool starts_character(const std::string& text, size_t at) {
  return at == text.size() || (static_cast<uint8_t>(text[at]) & 0xC0U) != 0x80U;
}

void check_words(const Words& words) {
  for (const std::string& word : words) {
    VW_CHECK(!word.empty() && word.size() <= text::kMaxWordBytes && valid_utf8(word));
    VW_CHECK(text::words_of(word) == Words{word});
  }
}

void check_counts(const std::string& text, const Words& words) {
  std::map<std::string, uint32_t> expected;
  for (const std::string& word : words) ++expected[word];
  const text::Counted counted = text::count_words(text);
  VW_CHECK(counted.length == words.size() && counted.words.size() == expected.size());
  auto next = expected.begin();
  for (const text::WordCount& item : counted.words) {
    VW_CHECK(item.word == next->first && item.count == next->second);
    ++next;
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 2) return 0;
  const std::string raw(as_text({data + 2, size - 2}));
  VW_CHECK(valid_utf8(make_valid(raw)));
  if (valid_utf8(raw)) VW_CHECK(make_valid(raw) == raw);
  const std::string text = make_valid(raw);
  const Words words = text::words_of(text);
  check_words(words);
  check_counts(text, words);

  size_t cut = (size_t{data[0]} * 256 + data[1]) % (text.size() + 1);
  while (!starts_character(text, cut)) --cut;
  const std::string first = text.substr(0, cut);
  const std::string second = text.substr(cut);
  Words joined = text::words_of(first);
  const Words rest = text::words_of(second);
  joined.insert(joined.end(), rest.begin(), rest.end());
  VW_CHECK(text::words_of(first + " " + second) == joined);
  for (const char* joiner : {"\xE2\x80\x8C", "\xE2\x80\x8D"}) VW_CHECK(text::words_of(first + joiner + second) == words);
  for (const char* mark : {"\xCC\x81", "\xE0\xA5\x8D", "\xE2\x83\x9D"}) {  // U+0301, U+094D, U+20DD
    VW_CHECK(text::words_of(first + "a" + mark + "b" + second).size() == text::words_of(first + "ab" + second).size());
  }
  return 0;
}
