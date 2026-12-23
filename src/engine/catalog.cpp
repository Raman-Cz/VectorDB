#include "engine/catalog.h"

#include <algorithm>

#include "base/plant.h"
#include "base/utf8.h"

namespace vw {
namespace {

constexpr size_t kMaxNameLength = 64;

Status no_field(const std::string& name, const char* kind) {
  return {Code::kNotFound, std::string("there is no ") + kind + " field " + name};
}
Status field_exists(const std::string& name, const char* kind) {
  return {Code::kAlreadyExists, std::string("there is already a ") + kind + " field " + name};
}

template <class Field, class Match>
const Field* find_field(const std::vector<Field>& fields, Match match) {
  const auto it = std::ranges::find_if(fields, match);
  return it == fields.end() ? nullptr : &*it;
}

// One builder for a new collection and for a change, so that both have the same rules.
class Builder {
 public:
  explicit Builder(store::Schema schema) : schema_(std::move(schema)) {}

  Status add_vector(const VectorFieldSpec& spec) {
    VW_TRY(check_name(spec.name, "vector field"));
    if (find_vector(schema_, spec.name) != nullptr) return field_exists(spec.name, "vector");
    if (schema_.vectors.size() >= store::kMaxVectorFields) return too_many("vector", store::kMaxVectorFields);
    if (spec.dim == 0) return invalid("vector field " + spec.name + " needs at least 1 number");
    if (spec.dim > store::kMaxDim) {
      return {Code::kTooLarge, "vector field " + spec.name + " has more than " + std::to_string(store::kMaxDim) + " numbers"};
    }
    const auto metric = static_cast<uint8_t>(spec.metric);
    if (metric < 1 || metric > 3) return invalid("vector field " + spec.name + " has an unknown metric");
    if (!valid_utf8(spec.model)) return invalid("the model name of " + spec.name + " is not valid UTF-8");
    if (spec.model.size() > store::kMaxModelBytes) {
      return {Code::kTooLarge, "the model name of " + spec.name + " has more than " + std::to_string(store::kMaxModelBytes) + " bytes"};
    }
    VW_ASSIGN(const uint32_t id, next_id());
    schema_.vectors.push_back({id, spec.name, spec.dim, metric, spec.model});
    return {};
  }

  Status add_text(const std::string& name) {
    VW_TRY(check_name(name, "text field"));
    if (find_text(schema_, name) != nullptr) return field_exists(name, "text");
    if (schema_.texts.size() >= store::kMaxOtherFields) return too_many("text", store::kMaxOtherFields);
    VW_ASSIGN(const uint32_t id, next_id());
    schema_.texts.push_back({id, name});
    return {};
  }

  Status add_field(const IndexedFieldSpec& spec) {
    VW_TRY(check_name(spec.name, "metadata field"));
    if (find_field(schema_.fields, [&](const auto& f) { return f.name == spec.name; }) != nullptr) {
      return field_exists(spec.name, "metadata");
    }
    if (schema_.fields.size() >= store::kMaxOtherFields) return too_many("metadata", store::kMaxOtherFields);
    const auto type = static_cast<uint8_t>(spec.type);
    if (type < 1 || type > 4) return invalid("metadata field " + spec.name + " has an unknown type");
    VW_ASSIGN(const uint32_t id, next_id());
    schema_.fields.push_back({id, spec.name, type});
    return {};
  }

  Status drop_vector(const std::string& name) {
    const store::VectorField* field = find_vector(schema_, name);
    if (field == nullptr) return no_field(name, "vector");
    if (field->id == schema_.default_vector) return invalid(name + " is the default vector field, so it cannot be dropped");
    std::erase_if(schema_.vectors, [&](const auto& f) { return f.name == name; });
    return {};
  }

  // With one vector field there is no choice, so it becomes the default without being named.
  void choose_only_vector() {
    if (schema_.default_vector == 0 && schema_.vectors.size() == 1) schema_.default_vector = schema_.vectors.front().id;
  }

  Result<store::Schema> finish() {
    VW_TRY(store::check_schema(schema_));
    return std::move(schema_);
  }

  store::Schema& schema() { return schema_; }

 private:
  static Status too_many(const char* kind, uint32_t limit) {
    return {Code::kTooLarge, "a collection has at most " + std::to_string(limit) + " " + kind + " fields"};
  }
  // Never lower than before, also after a drop. A file can still hold the values of a dropped
  // field, and a new field with its number would show them.
  Result<uint32_t> next_id() {
    if (VW_PLANT("engine.field_number_used_again")) return lowest_free_id();
    if (schema_.next_field_id == UINT32_MAX) return Status(Code::kTooLarge, "the collection has no field number left");
    return schema_.next_field_id++;
  }
  uint32_t lowest_free_id() const {
    uint32_t highest = 0;
    for (const auto& field : schema_.vectors) highest = std::max(highest, field.id);
    for (const auto& field : schema_.texts) highest = std::max(highest, field.id);
    for (const auto& field : schema_.fields) highest = std::max(highest, field.id);
    return highest + 1;
  }
  store::Schema schema_;
};

Status switch_default(store::Schema& schema, const std::string& name, bool force, const Totals& totals) {
  const store::VectorField* field = find_vector(schema, name);
  if (field == nullptr) return no_field(name, "vector");
  const auto with_value = totals.vectors.find(field->id);
  const uint64_t missing = totals.rows - (with_value == totals.vectors.end() ? 0 : with_value->second);
  if (missing > 0 && !force) {
    return invalid(std::to_string(missing) + " rows have no vector in the field " + name +
                   ". Fill them first, or use force to switch anyway");
  }
  schema.default_vector = field->id;
  return {};
}

}  // namespace

Status check_name(const std::string& name, const char* what) {
  const auto allowed = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
  };
  if (!name.empty() && name.size() <= kMaxNameLength && std::ranges::all_of(name, allowed)) return {};
  return invalid(std::string("the name of a ") + what + " has 1 to 64 characters: letters a to z, digits, '_' and '-'");
}

Result<store::Schema> make_schema(const CollectionSpec& spec, uint64_t collection, uint64_t seq) {
  VW_TRY(check_name(spec.name, "collection"));
  store::Schema empty;
  empty.collection = collection;
  empty.name = spec.name;
  empty.version = seq;
  Builder builder(std::move(empty));
  // In a new collection, only the request itself can have used the name of a field before.
  const auto added = [](const Status& status) { return status.code() == Code::kAlreadyExists ? invalid(status.message()) : status; };
  for (const VectorFieldSpec& field : spec.vectors) VW_TRY(added(builder.add_vector(field)));
  for (const std::string& name : spec.texts) VW_TRY(added(builder.add_text(name)));
  for (const IndexedFieldSpec& field : spec.fields) VW_TRY(added(builder.add_field(field)));
  if (!spec.default_vector.empty()) {
    const store::VectorField* field = find_vector(builder.schema(), spec.default_vector);
    if (field == nullptr) return invalid("the default vector field " + spec.default_vector + " is not in the list of vector fields");
    builder.schema().default_vector = field->id;
  }
  builder.choose_only_vector();
  if (spec.vectors.size() > 1 && builder.schema().default_vector == 0) {
    return invalid("a collection with several vector fields needs default_vector");
  }
  return builder.finish();
}

Result<store::Schema> change_schema(const store::Schema& schema, const SchemaChange& change, const Totals& totals,
                                    uint64_t seq) {
  const int actions = int{change.add_vector.has_value()} + int{change.drop_vector.has_value()} +
                      int{change.default_vector.has_value()} + int{change.add_text.has_value()} +
                      int{change.add_field.has_value()};
  if (actions != 1) return invalid("a change of the fields needs exactly one action, but this one has " + std::to_string(actions));
  if (change.force && !change.default_vector.has_value()) return invalid("force belongs to default_vector only");
  Builder builder(schema);
  builder.schema().version = seq;
  if (change.add_vector.has_value()) {
    VW_TRY(builder.add_vector(*change.add_vector));
    builder.choose_only_vector();
  }
  if (change.drop_vector.has_value()) VW_TRY(builder.drop_vector(*change.drop_vector));
  if (change.default_vector.has_value()) VW_TRY(switch_default(builder.schema(), *change.default_vector, change.force, totals));
  if (change.add_text.has_value()) VW_TRY(builder.add_text(*change.add_text));
  if (change.add_field.has_value()) VW_TRY(builder.add_field(*change.add_field));
  return builder.finish();
}

Status check_values(const IndexedFieldSpec& field, const RowSource& source, uint64_t seq) {
  Status result;
  source.visible_rows(seq, source.row_count()).for_each([&](uint32_t row) {
    if (!result.ok()) return;
    const std::string id(source.id(row));
    const auto metadata = filter::read_object(source.metadata(row));
    if (!metadata.ok()) {
      result = metadata.status().with_context("metadata of row " + id);
      return;
    }
    const auto value = metadata.value().find(field.name);
    if (value == metadata.value().end() || filter::accepts(field.type, value->second)) return;
    result = invalid("row " + id + " has a value in " + field.name + " that is not of the type " +
                     filter::field_type_name(field.type));
  });
  return result;
}

CollectionSpec spec_of(const store::Schema& schema) {
  CollectionSpec spec;
  spec.name = schema.name;
  for (const store::VectorField& field : schema.vectors) {
    spec.vectors.push_back({field.name, field.dim, metric_of(field), field.model});
    if (field.id == schema.default_vector) spec.default_vector = field.name;
  }
  for (const store::TextField& field : schema.texts) spec.texts.push_back(field.name);
  for (const store::IndexedField& field : schema.fields) spec.fields.push_back({field.name, type_of(field)});
  return spec;
}

Status check_next_schema(const store::Schema* before, const store::Schema& after, uint64_t seq) {
  VW_TRY(check_kinds(after));
  const auto wrong = [&](const std::string& what) { return damaged("the logged schema of " + after.name + " " + what); };
  if (after.version != seq) return wrong("has another version than its request");
  if (before == nullptr) return {};
  if (after.name != before->name) return wrong("has another name than the collection");
  if (after.next_field_id < before->next_field_id) return wrong("would give out a field number twice");
  // A number that is not in the old schema must be new. An old one must still mean the same.
  const auto known = [&](uint32_t id) { return id < before->next_field_id; };
  for (const store::VectorField& field : after.vectors) {
    const store::VectorField* old = find_vector(*before, field.id);
    if (old == nullptr && known(field.id)) return wrong("uses the number of a dropped field again");
    if (old != nullptr && *old != field) return wrong("changes the vector field " + field.name);
  }
  // No request can drop a text or a metadata field.
  if (!VW_PLANT("engine.logged_schema_can_drop_any_field")) {
    for (const store::TextField& field : before->texts) {
      if (find_text(after, field.id) == nullptr) return wrong("drops the text field " + field.name);
    }
    for (const store::IndexedField& field : before->fields) {
      if (std::ranges::find(after.fields, field) == after.fields.end()) return wrong("drops or changes the metadata field " + field.name);
    }
  }
  for (const store::TextField& field : after.texts) {
    const store::TextField* old = find_text(*before, field.id);
    if (old == nullptr ? known(field.id) : *old != field) return wrong("changes the text field " + field.name);
  }
  for (const store::IndexedField& field : after.fields) {
    const bool same = std::ranges::find(before->fields, field) != before->fields.end();
    if (!same && known(field.id)) return wrong("changes the metadata field " + field.name);
  }
  return {};
}

const store::VectorField* find_vector(const store::Schema& schema, const std::string& name) {
  return find_field(schema.vectors, [&](const auto& field) { return field.name == name; });
}
const store::VectorField* find_vector(const store::Schema& schema, uint32_t id) {
  return find_field(schema.vectors, [&](const auto& field) { return field.id == id; });
}
const store::TextField* find_text(const store::Schema& schema, const std::string& name) {
  return find_field(schema.texts, [&](const auto& field) { return field.name == name; });
}
const store::TextField* find_text(const store::Schema& schema, uint32_t id) {
  return find_field(schema.texts, [&](const auto& field) { return field.id == id; });
}

}  // namespace vw
