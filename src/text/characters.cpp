#include "text/characters.h"

#include <algorithm>
#include <iterator>

namespace vw::text {
namespace {

// The range that holds `code`, or null. Works for both tables.
template <class Range, size_t N>
const Range* find_range(const Range (&ranges)[N], uint32_t code) {
  const Range* after = std::upper_bound(std::begin(ranges), std::end(ranges), code,
                                        [](uint32_t value, const Range& range) { return value < range.first; });
  if (after == std::begin(ranges)) return nullptr;
  const Range* range = std::prev(after);
  return code <= range->last ? range : nullptr;
}

}  // namespace

table::Kind kind_of(uint32_t code) {
  if (code < 0x80) {  // most text; no search needed
    const uint32_t lower = code | 0x20;
    if (lower >= 'a' && lower <= 'z') return table::Kind::kLetter;
    return code >= '0' && code <= '9' ? table::Kind::kDigit : table::Kind::kOther;
  }
  const table::KindRange* range = find_range(table::kKindRanges, code);
  return range == nullptr ? table::Kind::kOther : range->kind;
}

uint32_t lower_of(uint32_t code) {
  if (code < 0x80) return code >= 'A' && code <= 'Z' ? code + 32 : code;
  const table::LowerRange* range = find_range(table::kLowerRanges, code);
  if (range == nullptr || (code - range->first) % range->step != 0) return code;
  return static_cast<uint32_t>(static_cast<int64_t>(code) + range->distance);
}

Character character_at(std::string_view text, size_t at) {
  // A byte after the end reads as 0, which never continues a character.
  const auto byte = [&](size_t i) { return at + i < text.size() ? static_cast<uint8_t>(text[at + i]) : 0U; };
  const uint32_t first = byte(0);
  if (first < 0x80) return {first, 1};
  if (first < 0xC2 || first > 0xF4) return {};
  const uint32_t size = first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
  uint32_t code = first & (0x7FU >> size);
  for (uint32_t i = 1; i < size; ++i) {
    const uint32_t next = byte(i);
    if ((next & 0xC0) != 0x80) return {};
    code = (code << 6) | (next & 0x3F);
  }
  const bool overlong = (size == 3 && code < 0x800) || (size == 4 && code < 0x10000);
  const bool surrogate = code >= 0xD800 && code <= 0xDFFF;
  if (overlong || surrogate || code > 0x10FFFF) return {};
  return {code, size};
}

}  // namespace vw::text
