#include "engine/rows.h"

#include <algorithm>

#include "base/plant.h"
#include "base/utf8.h"

namespace vw {
namespace {

bool is_control(uint32_t code) { return code < 0x20 || (code >= 0x7F && code < 0xA0); }

// What one row adds to the totals. `sign` is +1 or -1 in the arithmetic of unsigned numbers.
void count_row(const store::Schema& schema, const RowSource& source, uint32_t row, uint64_t sign, Totals& totals) {
  totals.rows += sign;
  for (const store::VectorField& field : schema.vectors) {
    if (!source.vector(field.id, row).empty()) totals.vectors[field.id] += sign;
  }
  for (const store::TextField& field : schema.texts) {
    if (!source.has_text(field.id, row)) continue;
    const text::Source* words = source.text_source(field.id);
    text::Totals& of_field = totals.texts[field.id];
    of_field.rows += sign;
    of_field.words += sign * (words == nullptr ? 0 : words->length_of(row));
  }
}

bool is_zero(uint64_t count) { return count == 0; }
bool is_zero(const text::Totals& totals) { return totals.rows == 0 && totals.words == 0; }
bool same(uint64_t a, uint64_t b) { return a == b; }
bool same(const text::Totals& a, const text::Totals& b) { return a.rows == b.rows && a.words == b.words; }

// Every entry of `a` is in `b`, or is zero.
template <class Map>
bool covered(const Map& a, const Map& b) {
  return std::all_of(a.begin(), a.end(), [&](const auto& entry) {
    const auto other = b.find(entry.first);
    return other == b.end() ? is_zero(entry.second) : same(entry.second, other->second);
  });
}

}  // namespace

Status check_id(std::string_view id) {
  if (id.empty()) return invalid("an id has no bytes");
  if (id.size() > kMaxIdBytes) {
    return {Code::kTooLarge, "an id has at most " + std::to_string(kMaxIdBytes) + " bytes, but this one has " +
                                 std::to_string(id.size())};
  }
  for (size_t at = 0; at < id.size();) {
    const Utf8Character character = utf8_character_at(id, at);
    if (character.bytes == 0) return invalid("an id is not valid UTF-8");
    if (is_control(character.code)) return invalid("an id has a control character");
    at += character.bytes;
  }
  return {};
}

Status check_kinds(const store::Schema& schema) {
  for (const store::VectorField& field : schema.vectors) {
    if (field.metric < 1 || field.metric > 3) return damaged("vector field " + field.name + " has an unknown metric");
  }
  for (const store::IndexedField& field : schema.fields) {
    if (field.type < 1 || field.type > 4) return damaged("metadata field " + field.name + " has an unknown type");
  }
  return {};
}

void Totals::add(const store::Schema& schema, const RowSource& source, uint32_t row) {
  const auto lock = source.text_lock();
  count_row(schema, source, row, 1, *this);
}

void Totals::remove(const store::Schema& schema, const RowSource& source, uint32_t row) {
  const auto lock = source.text_lock();
  count_row(schema, source, row, ~uint64_t{0}, *this);
}

void Totals::forget(uint32_t field) {
  vectors.erase(field);
  texts.erase(field);
}

Totals Totals::count(const store::Schema& schema, const std::vector<const RowSource*>& sources, uint64_t seq) {
  Totals totals;
  for (const RowSource* source : sources) {
    const auto lock = source->text_lock();
    source->visible_rows(seq, source->row_count()).for_each([&](uint32_t row) {
      count_row(schema, *source, row, 1, totals);
    });
  }
  return totals;
}

bool operator==(const Totals& a, const Totals& b) {
  return a.rows == b.rows && covered(a.vectors, b.vectors) && covered(b.vectors, a.vectors) &&
         covered(a.texts, b.texts) && covered(b.texts, a.texts);
}

}  // namespace vw
