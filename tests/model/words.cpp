#include "model/words.h"

namespace vw::model {
namespace {

enum class Kind { kOther, kLetter, kPaired, kJoiner };

Kind kind_of(char32_t c) {
  if ((c >= U'0' && c <= U'9') || (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z')) return Kind::kLetter;
  if (c >= 0xC0 && c <= 0xFF && c != 0xD7 && c != 0xF7) return Kind::kLetter;
  if (c >= 0x0900 && c <= 0x096F && c != 0x0964 && c != 0x0965) return Kind::kLetter;
  if ((c >= 0x3041 && c <= 0x3096) || (c >= 0x30A1 && c <= 0x30FA)) return Kind::kPaired;
  if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7A3)) return Kind::kPaired;
  if (c == 0x200C || c == 0x200D) return Kind::kJoiner;
  return Kind::kOther;
}

char32_t lower(char32_t c) {
  if (c >= U'A' && c <= U'Z') return c + 32;
  if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
  return c;
}

std::string encode(char32_t c) {
  const auto byte = [](char32_t value) { return static_cast<char>(static_cast<unsigned char>(value)); };
  if (c < 0x80) return {byte(c)};
  if (c < 0x800) return {byte(0xC0 | (c >> 6)), byte(0x80 | (c & 0x3F))};
  return {byte(0xE0 | (c >> 12)), byte(0x80 | ((c >> 6) & 0x3F)), byte(0x80 | (c & 0x3F))};
}

}  // namespace

std::optional<char32_t> next_character(std::string_view text, size_t& at) {
  const auto byte = [&](size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(text[i])); };
  const uint32_t first = byte(at);
  const size_t start = at++;
  if (first < 0x80) return static_cast<char32_t>(first);
  const size_t more = first >= 0xF0 ? 3 : first >= 0xE0 ? 2 : 1;
  if (first < 0xC2 || first > 0xF4 || start + more >= text.size()) return std::nullopt;
  uint32_t value = first & (more == 1 ? 0x1FU : more == 2 ? 0x0FU : 0x07U);
  for (size_t i = 1; i <= more; ++i) {
    if ((byte(start + i) & 0xC0U) != 0x80U) return std::nullopt;
    value = (value << 6) | (byte(start + i) & 0x3FU);
  }
  const uint32_t smallest = more == 1 ? 0x80 : more == 2 ? 0x800 : 0x10000;
  if (value < smallest || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) return std::nullopt;
  at = start + more + 1;
  return static_cast<char32_t>(value);
}

std::vector<std::string> words_in(std::string_view text) {
  std::vector<std::string> words;
  std::string word;                 // the letters of the current run
  std::vector<std::string> paired;  // the characters of the current Chinese, Japanese or Korean run
  const auto finish = [&] {
    if (!word.empty()) words.push_back(word);
    if (paired.size() == 1) words.push_back(paired[0]);
    for (size_t i = 1; i < paired.size(); ++i) words.push_back(paired[i - 1] + paired[i]);
    word.clear();
    paired.clear();
  };
  size_t at = 0;
  while (at < text.size()) {
    const std::optional<char32_t> c = next_character(text, at);
    const Kind kind = c ? kind_of(*c) : Kind::kOther;
    if (kind == Kind::kJoiner && !word.empty()) continue;
    if (kind == Kind::kLetter) {
      if (!paired.empty()) finish();
      word += encode(lower(*c));
    } else if (kind == Kind::kPaired) {
      if (!word.empty()) finish();
      paired.push_back(encode(*c));
    } else {
      finish();
    }
  }
  finish();
  return words;
}

}  // namespace vw::model
