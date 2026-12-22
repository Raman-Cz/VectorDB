// Unicode facts about one character, for words.cpp.
// Promise: answers equal the generated table for every number, also for numbers above U+10FFFF.
// Design: docs/DESIGN.md section 10.
#pragma once

#include <cstdint>

#include "text/unicode_table.h"

namespace vw::text {

table::Kind kind_of(uint32_t code);
// The simple lower case of a character, or the character itself.
uint32_t lower_of(uint32_t code);

}  // namespace vw::text
