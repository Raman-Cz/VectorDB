// Splits a text into search words, written from docs/DESIGN.md section 10.
// It knows only the characters that the workload uses: ASCII, Latin-1 letters, Devanagari,
// Chinese, Japanese and Korean. Everything else separates words. This is enough for a test and
// needs no Unicode tables.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vw::model {

// Reads one character and moves `at` behind it. Nothing: the bytes are not valid UTF-8, and `at`
// moves by one byte.
std::optional<char32_t> next_character(std::string_view text, size_t& at);

std::vector<std::string> words_in(std::string_view text);

}  // namespace vw::model
