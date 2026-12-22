#!/usr/bin/env python3
"""Writes src/text/unicode_table.h: which characters form words, and their simple lower case.

Run it as: .tools/bin/python tools/gen_unicode.py
The Unicode version is the one of this Python. A new version can change the words of a text, and
the words are stored in segment files. So a new table needs a new format version of these files.
"""
import pathlib
import sys
import unicodedata

OUTPUT = pathlib.Path(__file__).resolve().parent.parent / "src" / "text" / "unicode_table.h"

# Blocks with Chinese, Japanese and Korean writing. Only the letters in them count (and U+3007).
CJK_BLOCKS = [
    (0x1100, 0x11FF),    # Hangul Jamo
    (0x3005, 0x3007),    # iteration mark, closing mark, ideographic zero
    (0x3031, 0x3035),    # kana repeat marks
    (0x303B, 0x303C),    # vertical iteration mark, masu mark
    (0x3040, 0x30FF),    # Hiragana, Katakana
    (0x3100, 0x318F),    # Bopomofo, Hangul compatibility Jamo
    (0x31A0, 0x31BF),    # Bopomofo extended
    (0x31F0, 0x31FF),    # Katakana phonetic extensions
    (0x3400, 0x4DBF),    # ideographs, extension A
    (0x4E00, 0x9FFF),    # ideographs
    (0xA960, 0xA97F),    # Hangul Jamo extended A
    (0xAC00, 0xD7FF),    # Hangul syllables, Jamo extended B
    (0xF900, 0xFAFF),    # compatibility ideographs
    (0xFF66, 0xFFDC),    # half width Katakana and Hangul
    (0x1AFF0, 0x1B16F),  # Kana extended B, supplement, extended A, small kana
    (0x20000, 0x323AF),  # ideographs, extensions B to H
]
IDEOGRAPHIC_ZERO = 0x3007  # a "letter number" in Unicode, but part of ordinary Chinese dates


def kind_of(code: int) -> str:
    category = unicodedata.category(chr(code))
    if category[0] == "L" or code == IDEOGRAPHIC_ZERO:
        is_cjk = any(first <= code <= last for first, last in CJK_BLOCKS)
        return "kCjk" if is_cjk else "kLetter"
    if category[0] == "M":
        return "kMark"
    return "kDigit" if category == "Nd" else ""


def lower_of(code: int) -> int:
    lower = chr(code).lower()
    if len(lower) == 1:
        return ord(lower)
    # Python gives the full mapping. Only U+0130 (I with a dot) differs from the simple one.
    if code != 0x130:
        sys.exit(f"U+{code:04X} has an unexpected lower case of {len(lower)} characters")
    return ord("i")


def kind_ranges() -> list:
    ranges = []
    for code in range(sys.maxunicode + 1):
        kind = kind_of(code)
        if not kind:
            continue
        if ranges and ranges[-1][1] == code - 1 and ranges[-1][2] == kind:
            ranges[-1][1] = code
        else:
            ranges.append([code, code, kind])
    return ranges


def lower_ranges() -> list:
    """Each entry: first, last, step, distance. The step is 1, or 2 for upper and lower in turns."""
    ranges = []
    for code in range(sys.maxunicode + 1):
        distance = lower_of(code) - code
        if distance == 0:
            continue
        if ranges and ranges[-1][3] == distance:
            first, last, step, _ = ranges[-1]
            gap = code - last
            if gap == step or (first == last and gap in (1, 2)):
                ranges[-1][1:3] = [code, gap]
                continue
        ranges.append([code, code, 1, distance])
    return ranges


def lines_of(items: list) -> str:
    lines, line = [], "   "
    for item in items:
        if len(line) + len(item) + 2 > 110:
            lines.append(line)
            line = "   "
        line += f" {item},"
    return "\n".join([*lines, line])


def main() -> None:
    kinds, lowers = kind_ranges(), lower_ranges()
    totals = {kind: sum(r[1] - r[0] + 1 for r in kinds if r[2] == kind) for kind in ("kLetter", "kMark", "kDigit", "kCjk")}
    lowered = sum((r[1] - r[0]) // r[2] + 1 for r in lowers)
    text = f"""// GENERATED from Unicode {unicodedata.unidata_version} by tools/gen_unicode.py. Do not edit.
// Promise: the characters that form words, and their simple lower case. Sorted, without overlap.
// Design: docs/DESIGN.md section 10.
#pragma once

#include <cstdint>

namespace vw::text::table {{

enum class Kind : uint8_t {{ kOther, kLetter, kMark, kDigit, kCjk }};

struct KindRange {{
  uint32_t first;
  uint32_t last;
  Kind kind;
}};
// Holds first, first + step, first + 2 * step, up to last.
struct LowerRange {{
  uint32_t first;
  uint32_t last;
  uint32_t step;
  int32_t distance;  // lower case minus upper case
}};

// Words are stored in segments. Another version can give other words for the same text.
inline constexpr char kUnicodeVersion[] = "{unicodedata.unidata_version}";

// How many characters the tables hold. A test counts them again through the lookup functions.
inline constexpr uint32_t kLetters = {totals["kLetter"]};
inline constexpr uint32_t kMarks = {totals["kMark"]};
inline constexpr uint32_t kDigits = {totals["kDigit"]};
inline constexpr uint32_t kCjkCharacters = {totals["kCjk"]};
inline constexpr uint32_t kLowered = {lowered};

inline constexpr KindRange kKindRanges[] = {{
{lines_of([f"{{0x{a:X}, 0x{b:X}, Kind::{k}}}" for a, b, k in kinds])}
}};

inline constexpr LowerRange kLowerRanges[] = {{
{lines_of([f"{{0x{a:X}, 0x{b:X}, {s}, {d}}}" for a, b, s, d in lowers])}
}};

}}  // namespace vw::text::table
"""
    OUTPUT.write_text(text, encoding="utf-8")
    print(f"{OUTPUT}: {len(kinds)} kind ranges, {len(lowers)} lower case ranges, Unicode {unicodedata.unidata_version}")


if __name__ == "__main__":
    main()
