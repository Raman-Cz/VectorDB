#include "model/rules.h"

#include <algorithm>
#include <cmath>

#include "model/words.h"

namespace vw::model {
namespace {

using filter::Filter;
using filter::List;
using filter::Object;
using filter::Op;
using filter::Value;

// The request names no field, but the collection has none that could be meant.
const Codes kNoFieldToUse = {Code::kNotFound, Code::kInvalidArgument};

void add(Codes& codes, const Codes& more) { codes.insert(more.begin(), more.end()); }

void check_value(const Value& value, int depth, size_t& bytes, Codes& codes) {
  if (depth > kMetadataDepth) codes.insert(Code::kTooLarge);
  if (depth > 4 * kMetadataDepth) return;
  if (const auto* number = std::get_if<double>(&value.data)) {
    if (!std::isfinite(*number)) codes.insert(Code::kInvalidArgument);
  } else if (const auto* text = std::get_if<std::string>(&value.data)) {
    bytes += text->size();
    if (!is_utf8(*text)) codes.insert(Code::kInvalidArgument);
  } else if (const auto* list = std::get_if<List>(&value.data)) {
    for (const Value& item : *list) check_value(item, depth + 1, bytes, codes);
  } else if (const auto* object = std::get_if<Object>(&value.data)) {
    for (const auto& [key, item] : *object) {
      bytes += key.size();
      if (!is_utf8(key)) codes.insert(Code::kInvalidArgument);
      check_value(item, depth + 1, bytes, codes);
    }
  }
}

void check_metadata(const CollectionSpec& spec, const Object& metadata, Codes& codes) {
  size_t bytes = 0;
  check_value(Value{metadata}, 0, bytes, codes);
  if (bytes > kMetadataBytes) codes.insert(Code::kTooLarge);
  for (const auto& [key, value] : metadata) {
    const IndexedFieldSpec* field = find_field(spec, key);
    if (field != nullptr && !fits(field->type, value)) codes.insert(Code::kInvalidArgument);
  }
}

void check_text(const CollectionSpec& spec, const std::string& name, const std::string& text, Codes& codes) {
  if (!has_text(spec, name)) codes.insert(Code::kNotFound);
  if (!is_utf8(text)) codes.insert(Code::kInvalidArgument);
}

struct FilterSize {
  size_t parts = 0;
  size_t values = 0;
};

void check_filter_part(const Filter& filter, int depth, FilterSize& size, Codes& codes) {
  ++size.parts;
  size.values += filter.values.size();
  if (depth > kFilterDepth) codes.insert(Code::kTooLarge);
  if (depth > 4 * kFilterDepth) return;
  size_t bytes = 0;
  for (const Value& value : filter.values) check_value(value, 1, bytes, codes);
  bool good = true;
  switch (filter.op) {
    case Op::kAnd:
    case Op::kOr: good = !filter.children.empty(); break;
    case Op::kNot: good = filter.children.size() == 1; break;
    case Op::kIn: good = !filter.values.empty(); break;
    case Op::kExists: good = filter.values.empty(); break;
    default: good = filter.values.size() == 1; break;
  }
  if (!good) codes.insert(Code::kInvalidArgument);
  for (const Filter& child : filter.children) check_filter_part(child, depth + 1, size, codes);
}

}  // namespace

bool is_utf8(std::string_view text) {
  size_t at = 0;
  while (at < text.size()) {
    if (!next_character(text, at).has_value()) return false;
  }
  return true;
}

const VectorFieldSpec* find_vector(const CollectionSpec& spec, const std::string& name) {
  for (const VectorFieldSpec& field : spec.vectors) {
    if (field.name == name) return &field;
  }
  return nullptr;
}

const IndexedFieldSpec* find_field(const CollectionSpec& spec, const std::string& name) {
  for (const IndexedFieldSpec& field : spec.fields) {
    if (field.name == name) return &field;
  }
  return nullptr;
}

bool has_text(const CollectionSpec& spec, const std::string& name) {
  return std::find(spec.texts.begin(), spec.texts.end(), name) != spec.texts.end();
}

void check_name(const std::string& name, Codes& codes) {
  const bool good = std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
  if (name.empty() || name.size() > 64 || !good) codes.insert(Code::kInvalidArgument);
}

void check_id(const std::string& id, Codes& codes) {
  if (id.size() > kIdBytes) codes.insert(Code::kTooLarge);
  const bool control = std::any_of(id.begin(), id.end(), [](char c) {
    const auto byte = static_cast<unsigned char>(c);
    return byte < 0x20 || byte == 0x7F;
  });
  if (id.empty() || control || !is_utf8(id)) codes.insert(Code::kInvalidArgument);
}

void check_get(const std::vector<std::string>& ids, Codes& codes) {
  if (ids.empty()) codes.insert(Code::kInvalidArgument);
  if (ids.size() > kIdsPerGet) codes.insert(Code::kTooLarge);
  for (const std::string& id : ids) check_id(id, codes);
}

void check_vector(std::span<const float> vector, const VectorFieldSpec& field, Codes& codes) {
  if (vector.size() != field.dim) codes.insert(Code::kInvalidArgument);
  double squares = 0;
  for (const float number : vector) {
    if (!std::isfinite(number)) codes.insert(Code::kInvalidArgument);
    squares += static_cast<double>(number) * static_cast<double>(number);
  }
  if (field.metric == index::Metric::kCosine) {
    if (squares == 0) codes.insert(Code::kInvalidArgument);
  } else if (std::sqrt(squares) > 1e18) {
    codes.insert(Code::kInvalidArgument);
  }
}

void check_vector_field(const VectorFieldSpec& field, Codes& codes) {
  check_name(field.name, codes);
  if (field.dim == 0) codes.insert(Code::kInvalidArgument);
  if (field.dim > kNumbersInVector) codes.insert(Code::kTooLarge);
}

void check_spec(const CollectionSpec& spec, Codes& codes) {
  check_name(spec.name, codes);
  if (spec.vectors.size() > kVectorFields) codes.insert(Code::kTooLarge);
  std::set<std::string> vectors;
  for (const VectorFieldSpec& field : spec.vectors) {
    check_vector_field(field, codes);
    if (!vectors.insert(field.name).second) codes.insert(Code::kInvalidArgument);
  }
  std::set<std::string> texts;
  for (const std::string& name : spec.texts) {
    check_name(name, codes);
    if (!texts.insert(name).second) codes.insert(Code::kInvalidArgument);
  }
  std::set<std::string> fields;
  for (const IndexedFieldSpec& field : spec.fields) {
    check_name(field.name, codes);
    if (!fields.insert(field.name).second) codes.insert(Code::kInvalidArgument);
  }
  if (spec.default_vector.empty()) {
    if (spec.vectors.size() > 1) codes.insert(Code::kInvalidArgument);
  } else if (!vectors.contains(spec.default_vector)) {
    add(codes, kNoFieldToUse);
  }
}

bool fits(filter::FieldType type, const Value& value) {
  if (std::holds_alternative<std::nullptr_t>(value.data)) return true;
  switch (type) {
    case filter::FieldType::kString: return std::holds_alternative<std::string>(value.data);
    case filter::FieldType::kInt: return std::holds_alternative<int64_t>(value.data);
    case filter::FieldType::kBool: return std::holds_alternative<bool>(value.data);
    case filter::FieldType::kFloat:
      return std::holds_alternative<double>(value.data) || std::holds_alternative<int64_t>(value.data);
  }
  return false;
}

void check_rows(const CollectionSpec& spec, const std::vector<Row>& rows, Codes& codes) {
  if (rows.size() > kRowsPerRequest) codes.insert(Code::kTooLarge);
  for (const Row& row : rows) {
    check_id(row.id, codes);
    for (const auto& [name, vector] : row.vectors) {
      const VectorFieldSpec* field = find_vector(spec, name);
      if (field == nullptr) {
        codes.insert(Code::kNotFound);
      } else {
        check_vector(vector, *field, codes);
      }
    }
    size_t bytes = 0;
    for (const auto& [name, text] : row.texts) {
      check_text(spec, name, text, codes);
      bytes += text.size();
    }
    if (bytes > kTextBytes) codes.insert(Code::kTooLarge);
    check_metadata(spec, row.metadata, codes);
  }
}

void check_changes(const CollectionSpec& spec, const std::vector<RowChange>& changes, Codes& codes) {
  std::vector<Row> rows;
  for (const RowChange& change : changes) {
    Row row;
    row.id = change.id;
    for (const auto& [name, vector] : change.vectors) {
      if (vector.has_value()) {
        row.vectors[name] = *vector;
      } else if (find_vector(spec, name) == nullptr) {
        codes.insert(Code::kNotFound);
      }
    }
    for (const auto& [name, text] : change.texts) row.texts[name] = text.value_or("");
    for (const auto& [name, value] : change.metadata) row.metadata[name] = value.value_or(Value{});
    rows.push_back(std::move(row));
  }
  check_rows(spec, rows, codes);
}

void check_schema_change(const CollectionSpec& spec, const SchemaChange& change, Codes& codes) {
  const int actions = (change.add_vector ? 1 : 0) + (change.drop_vector ? 1 : 0) + (change.default_vector ? 1 : 0) +
                      (change.add_text ? 1 : 0) + (change.add_field ? 1 : 0);
  if (actions != 1) codes.insert(Code::kInvalidArgument);
  if (change.add_vector) {
    check_vector_field(*change.add_vector, codes);
    if (find_vector(spec, change.add_vector->name) != nullptr) codes.insert(Code::kAlreadyExists);
    if (spec.vectors.size() >= kVectorFields) codes.insert(Code::kTooLarge);
  }
  if (change.drop_vector) {
    if (find_vector(spec, *change.drop_vector) == nullptr) codes.insert(Code::kNotFound);
    if (spec.default_vector == *change.drop_vector) codes.insert(Code::kInvalidArgument);
  }
  if (change.default_vector && find_vector(spec, *change.default_vector) == nullptr) codes.insert(Code::kNotFound);
  if (change.add_text) {
    check_name(*change.add_text, codes);
    if (has_text(spec, *change.add_text)) codes.insert(Code::kAlreadyExists);
  }
  if (change.add_field) {
    check_name(change.add_field->name, codes);
    if (find_field(spec, change.add_field->name) != nullptr) codes.insert(Code::kAlreadyExists);
  }
}

void check_filter(const Filter& filter, Codes& codes) {
  FilterSize size;
  check_filter_part(filter, 1, size, codes);
  if (size.parts > kFilterParts || size.values > kFilterValues) codes.insert(Code::kTooLarge);
}

void add_field_names(const Filter& filter, std::set<std::string>& names) {
  if (filter.op != Op::kAnd && filter.op != Op::kOr && filter.op != Op::kNot) names.insert(filter.field);
  for (const Filter& child : filter.children) add_field_names(child, names);
}

void check_delete_filter(const CollectionSpec& spec, const Filter& filter, Codes& codes) {
  check_filter(filter, codes);
  std::set<std::string> names;
  add_field_names(filter, names);
  for (const std::string& name : names) {
    if (find_field(spec, name) == nullptr) codes.insert(Code::kNotFound);
  }
}

void check_search(const CollectionSpec& spec, const SearchRequest& request, Codes& codes) {
  if (!request.vector && !request.text) codes.insert(Code::kInvalidArgument);
  if (request.k == 0) codes.insert(Code::kInvalidArgument);
  if (request.k > kMaxK) codes.insert(Code::kTooLarge);
  if (request.effort < 10 || request.effort > 4096) codes.insert(Code::kInvalidArgument);
  if (request.filter) check_filter(*request.filter, codes);
  if (request.vector) {
    const std::string& name = request.vector_field.empty() ? spec.default_vector : request.vector_field;
    const VectorFieldSpec* field = find_vector(spec, name);
    if (field == nullptr) {
      add(codes, request.vector_field.empty() ? kNoFieldToUse : Codes{Code::kNotFound});
    } else {
      check_vector(*request.vector, *field, codes);
    }
  }
  if (request.text) {
    if (spec.texts.empty() && request.text_fields.empty()) add(codes, kNoFieldToUse);
    for (const std::string& name : request.text_fields) {
      if (!has_text(spec, name)) codes.insert(Code::kNotFound);
    }
    if (!is_utf8(*request.text) || words_in(*request.text).empty()) codes.insert(Code::kInvalidArgument);
  }
}

void check_list(const CollectionSpec& spec, const ListRequest& request, Codes& codes) {
  if (request.limit == 0) codes.insert(Code::kInvalidArgument);
  if (request.limit > kRowsPerPage) codes.insert(Code::kTooLarge);
  if (request.filter) check_filter(*request.filter, codes);
  if (!request.missing_vector.empty() && find_vector(spec, request.missing_vector) == nullptr) {
    codes.insert(Code::kNotFound);
  }
}

}  // namespace vw::model
