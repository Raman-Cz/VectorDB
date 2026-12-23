// The index bytes that the engine adds to a segment file.
// Promise: whoever writes and whoever reads a segment uses these names and forms only.
// Design: docs/DESIGN.md section 6.
//
// | Extra section | Content                                                                          |
// |---------------|----------------------------------------------------------------------------------|
// | fields        | version (1), then three lists: vector, text and indexed fields. A list is its     |
// |               | length (8) and the field numbers (4 each), rising. These are all fields of the    |
// |               | schema when the segment was made, also the ones without any value                 |
// | codes.<f>     | index::CodeSet of vector field f. Present if the field has a vector column        |
// | words.<f>     | one bit for each row, lowest bit first: 1 = the row has a text. Then a            |
// |               | text::SealedText. Present if the segment has a column for text field f            |
// | index.<f>     | filter::FieldIndex of each indexed field of the list                              |
// | origin        | version (1), newest seq (8), and the schema when the segment was made, in the     |
// |               | form of store::write_schema. No row was written by a request after `newest seq`   |
//
// The manifest is the truth about schemas. `origin` repeats it, so that salvage can give the rows
// their names when the manifest is lost. If two segments then hold the same id, the segment with the
// higher newest seq has the newer version: the other one was built before that version was written.
//
// The bits in words.<f> repeat what the text column knows, because the totals of a keyword search
// need them, and a reader must not open a text for that.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "base/bitmap.h"
#include "base/bytes.h"
#include "base/status.h"
#include "store/schema.h"

namespace vw::sections {

inline const std::string kFields = "fields";
inline const std::string kOrigin = "origin";
inline std::string codes(uint32_t field) { return "codes." + std::to_string(field); }
inline std::string words(uint32_t field) { return "words." + std::to_string(field); }
inline std::string index(uint32_t field) { return "index." + std::to_string(field); }

struct FieldList {
  std::vector<uint32_t> vectors;
  std::vector<uint32_t> texts;
  std::vector<uint32_t> indexed;

  void write(ByteWriter& out) const {
    out.put(uint8_t{1});
    for (const std::vector<uint32_t>* list : {&vectors, &texts, &indexed}) {
      out.put(uint64_t{list->size()});
      for (const uint32_t field : *list) out.put(field);
    }
  }
  static Result<FieldList> read(ByteSpan bytes) {
    ByteReader in(bytes);
    FieldList fields;
    if (in.get<uint8_t>() != 1) return damaged("the field list has an unknown version");
    for (std::vector<uint32_t>* list : {&fields.vectors, &fields.texts, &fields.indexed}) {
      list->resize(in.get_count(sizeof(uint32_t)));
      for (uint32_t& field : *list) field = in.get<uint32_t>();
      if (std::adjacent_find(list->begin(), list->end(), std::greater_equal<>()) != list->end()) {
        return damaged("the field numbers in the field list do not rise");
      }
    }
    if (!in.at_end()) return damaged("the field list has a wrong length");
    return fields;
  }
  static FieldList of(const store::Schema& schema) {
    FieldList fields;
    for (const store::VectorField& field : schema.vectors) fields.vectors.push_back(field.id);
    for (const store::TextField& field : schema.texts) fields.texts.push_back(field.id);
    for (const store::IndexedField& field : schema.fields) fields.indexed.push_back(field.id);
    for (auto* list : {&fields.vectors, &fields.texts, &fields.indexed}) std::sort(list->begin(), list->end());
    return fields;
  }
  friend bool operator==(const FieldList&, const FieldList&) = default;
};
// The order in which a FieldFinder is fast.
inline std::vector<const store::IndexedField*> fields_by_name(const store::Schema& schema) {
  std::vector<const store::IndexedField*> fields;
  for (const store::IndexedField& field : schema.fields) fields.push_back(&field);
  std::ranges::sort(fields, {}, [](const store::IndexedField* field) -> const std::string& { return field->name; });
  return fields;
}
inline bool contains(const std::vector<uint32_t>& rising, uint32_t field) {
  return std::binary_search(rising.begin(), rising.end(), field);
}

struct Origin {
  store::Schema schema;
  uint64_t newest_seq = 0;

  void write(ByteWriter& out) const {
    out.put(uint8_t{1});
    out.put(newest_seq);
    store::write_schema(out, schema);
  }
  static Result<Origin> read(ByteSpan bytes) {
    ByteReader in(bytes);
    Origin origin;
    if (in.get<uint8_t>() != 1) return damaged("the origin has an unknown version");
    origin.newest_seq = in.get<uint64_t>();
    VW_ASSIGN(origin.schema, store::read_schema(in));
    if (!in.at_end()) return damaged("the origin has a wrong length");
    return origin;
  }
};

inline void write_bits(ByteWriter& out, const Bitmap& rows) {
  Bytes bits((uint64_t{rows.size()} + 7) / 8, 0);
  rows.for_each([&](uint32_t row) { bits[row / 8] = static_cast<uint8_t>(bits[row / 8] | (1U << (row % 8))); });
  out.put_bytes(bits);
}
inline Result<Bitmap> read_bits(ByteReader& in, uint32_t rows) {
  const ByteSpan bits = in.get_bytes((uint64_t{rows} + 7) / 8);
  if (!in.ok()) return damaged("the list of rows with a text is too short");
  if (rows % 8 != 0 && (bits.back() >> (rows % 8)) != 0) {
    return damaged("the list of rows with a text names a row that does not exist");
  }
  Bitmap out(rows);
  for (uint32_t row = 0; row < rows; ++row) {
    if (((bits[row / 8] >> (row % 8)) & 1U) != 0) out.set(row);
  }
  return out;
}

}  // namespace vw::sections
