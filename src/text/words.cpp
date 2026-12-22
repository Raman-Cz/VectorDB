#include <algorithm>

#include "base/plant.h"
#include "text/characters.h"
#include "text/text.h"

namespace vw::text {
namespace {

using table::Kind;

void append_character(std::string& out, uint32_t code) {
  const auto put = [&](uint32_t byte) { out.push_back(static_cast<char>(static_cast<uint8_t>(byte))); };
  if (code < 0x80) {
    put(code);
  } else if (code < 0x800) {
    put(0xC0 | (code >> 6));
    put(0x80 | (code & 0x3F));
  } else if (code < 0x10000) {
    put(0xE0 | (code >> 12));
    put(0x80 | ((code >> 6) & 0x3F));
    put(0x80 | (code & 0x3F));
  } else {
    put(0xF0 | (code >> 18));
    put(0x80 | ((code >> 12) & 0x3F));
    put(0x80 | ((code >> 6) & 0x3F));
    put(0x80 | (code & 0x3F));
  }
}

class WordSplitter {
 public:
  void add(uint32_t code, Kind kind) {
    switch (kind) {
      case Kind::kLetter:
      case Kind::kDigit:
        if (run_ == Run::kCjk) end_run();
        run_ = Run::kPlain;
        grow(current_, lower_of(code));
        break;
      case Kind::kMark:
        // A mark belongs to the character before it. After a sign or an emoji it is not a word.
        if (run_ != Run::kNone) grow(current_, code);
        break;
      case Kind::kCjk:
        if (run_ == Run::kPlain) end_run();
        if (run_ == Run::kCjk) next_cjk_character();
        run_ = Run::kCjk;
        grow(current_, code);
        break;
      case Kind::kOther:
        end_run();
        break;
    }
  }

  std::vector<std::string> finish() {
    end_run();
    return std::move(words_);
  }

 private:
  enum class Run { kNone, kPlain, kCjk };

  // Stops at one character above the limit. emit() then cuts at a character, not inside one.
  static void grow(std::string& word, uint32_t code) {
    if (word.size() <= kMaxWordBytes) append_character(word, code);
  }

  void emit(std::string word) {
    if (word.size() > kMaxWordBytes) {
      size_t end = kMaxWordBytes;
      while ((static_cast<uint8_t>(word[end]) & 0xC0) == 0x80) --end;
      word.resize(end);
    }
    words_.push_back(std::move(word));
  }

  void next_cjk_character() {
    if (!previous_.empty()) emit(previous_ + current_);
    previous_ = std::move(current_);
    current_.clear();
  }

  void end_run() {
    if (run_ == Run::kNone) return;
    emit(previous_ + current_);  // `previous_` is empty for a plain word and for a single character
    previous_.clear();
    current_.clear();
    run_ = Run::kNone;
  }

  Run run_ = Run::kNone;
  std::string previous_;  // the CJK character before `current_`, with its marks
  std::string current_;   // a plain word, or one CJK character with its marks
  std::vector<std::string> words_;
};

}  // namespace

bool valid_utf8(std::string_view text) {
  for (size_t at = 0; at < text.size();) {
    const Character character = character_at(text, at);
    if (character.bytes == 0) return false;
    at += character.bytes;
  }
  return true;
}

std::vector<std::string> words_of(std::string_view text) {
  const bool drop_digits = VW_PLANT("text.digits_dropped");
  const bool drop_marks = VW_PLANT("text.marks_split_words");
  WordSplitter splitter;
  for (size_t at = 0; at < text.size();) {
    const Character character = character_at(text, at);
    Kind kind = character.bytes == 0 ? Kind::kOther : kind_of(character.code);
    if ((drop_digits && kind == Kind::kDigit) || (drop_marks && kind == Kind::kMark)) kind = Kind::kOther;
    splitter.add(character.code, kind);
    at += std::max(character.bytes, 1U);
  }
  return splitter.finish();
}

Counted count_words(std::string_view text) {
  std::vector<std::string> words = words_of(text);
  Counted counted;
  counted.length = static_cast<uint32_t>(words.size());
  std::sort(words.begin(), words.end());
  for (std::string& word : words) {
    if (counted.words.empty() || counted.words.back().word != word) counted.words.push_back({std::move(word), 0});
    ++counted.words.back().count;
  }
  return counted;
}

}  // namespace vw::text
