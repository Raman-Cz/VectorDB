// What the writer and the reader of a segment share: section names, limits and the id table.
// Promise: the work to build an id table is limited, whatever ids a file or a client brings.
// Design: docs/DESIGN.md section 6.
//
// Segment, format version 1: a container (container.cpp) of kind 2 with these sections. R is the
// number of rows. <f> is a field number in decimal. Names of fields are never stored here, so a
// new field with an old name cannot show old data.
//
// | Section           | Content                                                                 |
// |-------------------|-------------------------------------------------------------------------|
// | rows              | 4 bytes R. Then 8 bytes count of text fields, and 4 bytes <f> for each. |
// |                   | Then 8 bytes count of vector fields, and for each 4 bytes <f> and       |
// |                   | 4 bytes dim. Both lists rise by <f>. R is at most 4294967294            |
// | ids.starts        | R + 1 numbers of 8 bytes. Row r owns the bytes starts[r] to             |
// |                   | starts[r + 1] of ids.bytes. The first is 0, they never fall, the last   |
// |                   | is the length of ids.bytes                                              |
// | ids.bytes         | all ids, one after the other                                            |
// | metadata.starts   | like ids.starts, for metadata.bytes                                     |
// | metadata.bytes    | the stored metadata of all rows                                         |
// | text.<f>.starts   | like ids.starts, for text.<f>.bytes. A row without text has length 0    |
// | text.<f>.present  | one bit for each row, lowest bit first: 1 = the row has a text, which   |
// |                   | can be empty. Bits behind the last row are 0                            |
// | text.<f>.bytes    | the texts of all rows                                                   |
// | vectors.<f>.rows  | row numbers of 4 bytes, rising. Empty means: every row has a vector     |
// | vectors.<f>.data  | dim numbers of 4 bytes (IEEE float) for each vector                     |
// | extra.<name>      | index bytes. This module does not read them                             |
//
// No two rows have the same id. The table that finds a row by its id is not stored (D28).
#pragma once

#include <bit>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "base/bytes.h"
#include "base/checksum.h"
#include "base/status.h"

namespace vw::store::format {

inline constexpr uint64_t kMaxRows = UINT32_MAX - 1;  // row + 1 must fit into a place of the id table

inline const std::string kRows = "rows";
inline const std::string kIdStarts = "ids.starts";
inline const std::string kIdBytes = "ids.bytes";
inline const std::string kMetadataStarts = "metadata.starts";
inline const std::string kMetadataBytes = "metadata.bytes";
inline const std::string kExtra = "extra.";
inline constexpr uint64_t kFixedSections = 5;

inline std::string text_section(uint32_t field, const char* part) {
  return "text." + std::to_string(field) + "." + part;
}
inline std::string vector_section(uint32_t field, const char* part) {
  return "vectors." + std::to_string(field) + "." + part;
}

// The id table has a power of two of places, at least two for each row. A place holds row + 1, or 0
// if it is empty. The search for an id starts at first_place and goes up, round the end, until it
// finds the id or an empty place. For an unknown id that is 2.5 places on average.
inline uint64_t id_table_places(uint64_t rows) { return std::bit_ceil(2 * rows); }
inline uint64_t first_place(std::string_view id, const HashKey& key, uint64_t places) {
  return siphash(as_bytes(id), key) & (places - 1);
}
// kInvalidArgument if two rows have the same id, or if the ids need more than 16 steps for each row
// plus 1024. Normal ids need about 1.5. Only somebody who knows the key can choose ids that need more.
Result<std::vector<uint32_t>> build_id_table(uint32_t rows, const std::function<std::string_view(uint32_t)>& id_of,
                                             const HashKey& key);

}  // namespace vw::store::format
