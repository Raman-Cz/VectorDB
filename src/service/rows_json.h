// Rows, filters and values between JSON and the engine.
// Promise: integers stay integers, floats stay floats, and nothing that the user sent is dropped
// without an error. The engine checks names, sizes and limits; this part checks the shape only.
// Design: docs/API.md sections 3, 4 and 6.
#pragma once

#include <optional>
#include <string>

#include "engine/database.h"
#include "service/fields.h"
#include "service/json_writer.h"

namespace vw::service {

Result<filter::Value> to_value(Json json);
Result<filter::Filter> to_filter(Json json);

// Reads the rows of one request. "vector" and a plain "text" name no field, so their meaning comes
// from the collection. We ask for it once, and only if a row needs it.
class RowReader {
 public:
  RowReader(const Database& database, std::string collection) : database_(database), collection_(std::move(collection)) {}

  Result<Row> read_row(Json json) { return read<Row>(std::move(json)); }
  // For set: a null in "vectors", "text" or "metadata" removes this part.
  Result<RowChange> read_change(Json json) { return read<RowChange>(std::move(json)); }
  Result<std::string> default_vector();

 private:
  template <class AnyRow>
  Result<AnyRow> read(Json json);
  template <class AnyRow>
  Status read_vectors(Fields& fields, AnyRow& row);
  template <class AnyRow>
  Status read_texts(Fields& fields, AnyRow& row);
  Result<std::string> only_text_field();
  Status load_spec();

  const Database& database_;
  const std::string collection_;
  std::optional<CollectionSpec> spec_;
};

// "include": ["vectors", "text", "metadata"]. If it is missing, `out` stays as it is.
Status read_include(Fields& fields, Include& out);
// One object with the id and each part that was asked for, also an empty one: then the row does not
// have it.
void write_row(JsonWriter& out, const Row& row, Include include);
// The same without the brackets, for an object that has more keys.
void write_row_members(JsonWriter& out, const Row& row, Include include);

}  // namespace vw::service
