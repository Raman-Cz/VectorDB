// The one place that knows the rules of UTF-8.
// Promise: accepts exactly the byte sequences of RFC 3629: no overlong forms, no surrogates and
// nothing above U+10FFFF. No function reads outside the text.
// Design: docs/CODE_RULES.md rule 8.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace vw {

struct Utf8Character {
  uint32_t code = 0;
  uint32_t bytes = 0;  // 0 means that the bytes at this place are not valid
};
// Reads the character that starts at `at`. `at` must be below the size of the text.
Utf8Character utf8_character_at(std::string_view text, size_t at);

bool valid_utf8(std::string_view text);

// The start of a valid text: at most `max_bytes` bytes, and never a part of a character.
std::string_view utf8_prefix(std::string_view text, size_t max_bytes);

}  // namespace vw
