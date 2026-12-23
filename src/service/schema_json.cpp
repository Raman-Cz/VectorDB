#include "service/schema_json.h"

#include <algorithm>

#include "base/plant.h"

namespace vw::service {
namespace {

constexpr filter::FieldType kTypes[] = {filter::FieldType::kString, filter::FieldType::kInt, filter::FieldType::kFloat,
                                        filter::FieldType::kBool};
struct NamedMetric {
  const char* name;
  index::Metric metric;
};
constexpr NamedMetric kMetrics[] = {
    {"cosine", index::Metric::kCosine}, {"dot", index::Metric::kDot}, {"l2", index::Metric::kL2}};

Result<filter::FieldType> type_named(const std::string& name) {
  for (const filter::FieldType type : kTypes) {
    if (name == filter::field_type_name(type)) return type;
  }
  return invalid("a field has the type string, int, float or bool, not " + in_quotes(name));
}
Result<index::Metric> metric_named(const std::string& name) {
  for (const NamedMetric& entry : kMetrics) {
    if (name == entry.name) return entry.metric;
  }
  return invalid("a metric is cosine, dot or l2, not " + in_quotes(name));
}
const char* name_of(index::Metric metric) {
  for (const NamedMetric& entry : kMetrics) {
    if (metric == entry.metric) return entry.name;
  }
  return "unknown";
}

// {"dim": 384, "metric": "cosine", "model": "my-model"}. The name is not in it.
Status read_vector_field(Fields& fields, VectorFieldSpec& out) {
  std::string metric;
  VW_TRY(fields.require("dim", out.dim));
  VW_TRY(fields.require("metric", metric));
  VW_TRY(fields.read("model", out.model));
  VW_ASSIGN(out.metric, metric_named(metric));
  return fields.finish();
}

// An empty name means "not given" in the engine. From a user it is a mistake.
Status refuse_empty(const std::optional<std::string>& name, const char* key) {
  if (name && name->empty()) return invalid(in_quotes(key) + " is empty");
  return {};
}

}  // namespace

Result<CollectionSpec> read_spec(Fields& fields) {
  CollectionSpec spec;
  VW_TRY(fields.require("name", spec.name));
  Json vectors{JsonObject{}};
  VW_TRY(fields.read("vectors", vectors));
  auto* by_name = std::get_if<JsonObject>(&vectors.data);
  if (by_name == nullptr) return invalid("'vectors' must be an object with field names");
  for (auto& [name, content] : *by_name) {
    VW_ASSIGN(Fields of_field, Fields::of(std::move(content), "vector field " + in_quotes(name)));
    VectorFieldSpec& field = spec.vectors.emplace_back();
    field.name = name;
    VW_TRY(read_vector_field(of_field, field));
  }
  std::optional<std::string> default_vector;
  VW_TRY(fields.read("default_vector", default_vector));
  VW_TRY(refuse_empty(default_vector, "default_vector"));
  spec.default_vector = default_vector.value_or("");
  VW_TRY(fields.read("text", spec.texts));
  Json types{JsonObject{}};
  VW_TRY(fields.read("fields", types));
  auto* type_of = std::get_if<JsonObject>(&types.data);
  if (type_of == nullptr) return invalid("'fields' must be an object with field names and types");
  for (const auto& [name, content] : *type_of) {
    const auto* type = std::get_if<std::string>(&content.data);
    if (type == nullptr) return invalid("the type of the field " + in_quotes(name) + " must be a string");
    VW_ASSIGN(const filter::FieldType known, type_named(*type));
    spec.fields.push_back({name, known});
  }
  return spec;
}

Result<SchemaChange> read_change(Fields& fields) {
  SchemaChange change;
  if (std::optional<Json> json = fields.take("add_vector")) {
    VW_ASSIGN(Fields of_field, Fields::of(std::move(*json), "'add_vector'"));
    VectorFieldSpec& field = change.add_vector.emplace();
    VW_TRY(of_field.require("name", field.name));
    VW_TRY(read_vector_field(of_field, field));
  }
  if (std::optional<Json> json = fields.take("add_field")) {
    VW_ASSIGN(Fields of_field, Fields::of(std::move(*json), "'add_field'"));
    IndexedFieldSpec& field = change.add_field.emplace();
    std::string type;
    VW_TRY(of_field.require("name", field.name));
    VW_TRY(of_field.require("type", type));
    VW_ASSIGN(field.type, type_named(type));
    VW_TRY(of_field.finish());
  }
  VW_TRY(fields.read("drop_vector", change.drop_vector));
  VW_TRY(fields.read("default_vector", change.default_vector));
  VW_TRY(fields.read("add_text", change.add_text));
  VW_TRY(fields.read("force", change.force));
  return change;
}

void write_spec(JsonWriter& out, const CollectionSpec& spec) {
  out.begin_object();
  out.member("name", spec.name);
  out.key("vectors");
  out.begin_object();
  for (const VectorFieldSpec& field : spec.vectors) {
    out.key(field.name);
    out.begin_object();
    out.member("dim", uint64_t{field.dim});
    out.member("metric", name_of(field.metric));
    if (!field.model.empty()) out.member("model", field.model);
    out.end_object();
  }
  out.end_object();
  if (!spec.default_vector.empty()) out.member("default_vector", spec.default_vector);
  out.member("text", spec.texts);
  out.key("fields");
  out.begin_object();
  for (const IndexedFieldSpec& field : spec.fields) out.member(field.name, filter::field_type_name(field.type));
  out.end_object();
  out.end_object();
}

Result<Stats> stats_of(const Database& database) {
  Stats stats = database.stats();
  if (stats.closed && !VW_PLANT("service.closed_database_looks_empty")) return invalid(stats.read_only_reason);
  return stats;
}

Result<CollectionSpec> spec_of(const Database& database, const std::string& collection) {
  VW_ASSIGN(Stats stats, stats_of(database));
  const auto found = stats.collections.find(collection);
  if (found == stats.collections.end()) return Status(Code::kNotFound, "there is no collection " + in_quotes(collection));
  return std::move(found->second.spec);
}

bool same_schema(CollectionSpec a, CollectionSpec b) {
  // The JSON has every property, so a new one cannot be forgotten here.
  const auto text_of = [](CollectionSpec& spec) {
    spec.name.clear();
    std::ranges::sort(spec.vectors, {}, &VectorFieldSpec::name);
    std::ranges::sort(spec.texts);
    std::ranges::sort(spec.fields, {}, &IndexedFieldSpec::name);
    JsonWriter out;
    write_spec(out, spec);
    return out.take();
  };
  return text_of(a) == text_of(b);
}

}  // namespace vw::service
