// Unicode facts about one character, for words.cpp.
// Promise: answers equal the generated table for every number, also for numbers above U+10FFFF.
// Design: docs/DESIGN.md section 10.
#pragma once

#include <cstdint>
#include <string_view>

#include "text/unicode_table.h"

namespace vw::text {

table::Kind kind_of(uint32_t code);
// The simple lower case of a character, or the character itself.
uint32_t lower_of(uint32_t code);

struct Character {
  uint32_t code = 0;
  uint32_t bytes = 0;  // 0 means that the bytes here are not valid UTF-8
};
// Reads the character that starts at `at`. `at` must be below the size of the text.
Character character_at(std::string_view text, size_t at);

}  // namespace vw::text
