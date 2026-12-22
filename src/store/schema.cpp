#include "store/schema.h"

#include <set>

#include "base/plant.h"

namespace vw::store {
namespace {

// The shortest stored field: a number and the length of an empty name.
constexpr uint64_t kMinFieldBytes = 8;

template <class Field>
Status check_names(const std::vector<Field>& fields, size_t limit, const char* kind) {
  if (fields.size() > limit) return invalid(std::string("too many ") + kind + " fields");
  std::set<std::string> names;
  for (const Field& field : fields) {
    if (field.name.empty()) return invalid(std::string("a ") + kind + " field has no name");
    if (field.name.size() > kMaxNameBytes) return invalid(std::string("the name of a ") + kind + " field is too long");
    if (!names.insert(field.name).second) {
      return invalid(std::string("two ") + kind + " fields have the name " + field.name);
    }
  }
  return {};
}

}  // namespace

Status check_schema(const Schema& schema) {
  if (schema.collection == 0) return invalid("a collection has the number 0");
  if (schema.name.empty() || schema.name.size() > kMaxNameBytes) return invalid("a collection name is empty or too long");
  VW_TRY(check_names(schema.vectors, kMaxVectorFields, "vector"));
  VW_TRY(check_names(schema.texts, kMaxOtherFields, "text"));
  VW_TRY(check_names(schema.fields, kMaxOtherFields, "metadata"));

  std::set<uint32_t> numbers;
  const auto take = [&](uint32_t id) { return id != 0 && id < schema.next_field_id && numbers.insert(id).second; };
  bool numbers_ok = true;
  bool default_exists = schema.default_vector == 0;
  for (const VectorField& field : schema.vectors) {
    numbers_ok = take(field.id) && numbers_ok;
    default_exists = default_exists || field.id == schema.default_vector;
    if (field.dim == 0 || field.dim > kMaxDim) return invalid("vector field " + field.name + " has a wrong dimension");
    if (field.model.size() > kMaxModelBytes) return invalid("the model name of " + field.name + " is too long");
  }
  for (const TextField& field : schema.texts) numbers_ok = take(field.id) && numbers_ok;
  for (const IndexedField& field : schema.fields) numbers_ok = take(field.id) && numbers_ok;
  if (!numbers_ok) return invalid("collection " + schema.name + " has a field number that is 0, repeated or too high");
  if (!default_exists) return invalid("the default vector field of " + schema.name + " does not exist");
  return {};
}

void write_schema(ByteWriter& out, const Schema& schema) {
  out.put(schema.collection);
  out.put_string(schema.name);
  out.put(schema.version);
  out.put(schema.next_field_id);
  out.put(schema.default_vector);
  out.put(uint64_t{schema.vectors.size()});
  for (const VectorField& field : schema.vectors) {
    out.put(field.id);
    out.put_string(field.name);
    out.put(field.dim);
    out.put(field.metric);
    out.put_string(field.model);
  }
  out.put(uint64_t{schema.texts.size()});
  for (const TextField& field : schema.texts) {
    out.put(field.id);
    out.put_string(field.name);
  }
  out.put(uint64_t{schema.fields.size()});
  for (const IndexedField& field : schema.fields) {
    out.put(field.id);
    out.put_string(field.name);
    out.put(field.type);
  }
}

Result<Schema> read_schema(ByteReader& in) {
  Schema schema;
  schema.collection = in.get<uint64_t>();
  schema.name = in.get_string(kMaxNameBytes);
  schema.version = in.get<uint64_t>();
  schema.next_field_id = in.get<uint32_t>();
  schema.default_vector = in.get<uint32_t>();
  // The limits are checked while reading, so a hostile count ends the loop early.
  const uint64_t vectors = in.get_count(kMinFieldBytes);
  for (uint64_t i = 0; i < vectors && in.ok() && i <= kMaxVectorFields; ++i) {
    VectorField& field = schema.vectors.emplace_back();
    field.id = in.get<uint32_t>();
    field.name = in.get_string(kMaxNameBytes);
    field.dim = in.get<uint32_t>();
    field.metric = in.get<uint8_t>();
    field.model = in.get_string(kMaxModelBytes);
  }
  const uint64_t texts = in.get_count(kMinFieldBytes);
  for (uint64_t i = 0; i < texts && in.ok() && i <= kMaxOtherFields; ++i) {
    TextField& field = schema.texts.emplace_back();
    field.id = in.get<uint32_t>();
    field.name = in.get_string(kMaxNameBytes);
  }
  const uint64_t fields = in.get_count(kMinFieldBytes);
  for (uint64_t i = 0; i < fields && in.ok() && i <= kMaxOtherFields; ++i) {
    IndexedField& field = schema.fields.emplace_back();
    field.id = in.get<uint32_t>();
    field.name = in.get_string(kMaxNameBytes);
    field.type = in.get<uint8_t>();
  }
  if (!in.ok()) return damaged("a stored schema is incomplete");
  if (VW_PLANT("store.schema_not_checked")) return schema;
  const Status status = check_schema(schema);
  if (!status.ok()) return damaged("a stored schema breaks a rule: " + status.message());
  return schema;
}

}  // namespace vw::store
