// The search call (docs/API.md section 5).
#include "base/plant.h"
#include "service/calls.h"
#include "service/json_writer.h"
#include "service/rows_json.h"

namespace vw::service {
namespace {

// One filter within the limits can take 3 s for a single row.
constexpr uint32_t kDefaultTimeLimitMs = 10'000;

const char* name_of(Method method) {
  switch (method) {
    case Method::kScan: return "scan";
    case Method::kGraph: return "graph";
    case Method::kMixed: return VW_PLANT("service.mixed_is_called_graph") ? "graph" : "mixed";
  }
  return "unknown";
}

// For the engine, an empty name and an empty list mean "the default". From a user they are mistakes.
Status read_names(Fields& fields, SearchRequest& request) {
  std::optional<std::string> vector_field;
  std::optional<std::vector<std::string>> text_fields;
  VW_TRY(fields.read("vector_field", vector_field));
  VW_TRY(fields.read("text_fields", text_fields));
  if (vector_field && vector_field->empty()) return {Code::kNotFound, "there is no vector field ''"};
  if (text_fields && text_fields->empty()) return invalid("'text_fields' needs at least one name");
  request.vector_field = vector_field.value_or("");
  if (text_fields && !VW_PLANT("service.text_fields_ignored")) request.text_fields = std::move(*text_fields);
  return {};
}

void write_hit(JsonWriter& out, const SearchHit& hit, Include include) {
  out.begin_object();
  write_row_members(out, hit.row, include);
  out.member("score", hit.score);
  if (hit.vector_score) out.member("vector_score", *hit.vector_score);
  if (hit.text_score) out.member("text_score", *hit.text_score);
  out.end_object();
}

}  // namespace

Status read_time_limit(Fields& fields, uint32_t& limit_ms) {
  const bool given = fields.has("time_limit_ms");
  VW_TRY(fields.read("time_limit_ms", limit_ms));
  // For the engine, 0 means no limit.
  if (given && limit_ms == 0) return invalid("'time_limit_ms' must be at least 1");
  return {};
}

CallResult search(Call& call) {
  SearchRequest request;
  VW_TRY(call.fields.read("vector", request.vector));
  VW_TRY(call.fields.read("text", request.text));
  VW_TRY(read_names(call.fields, request));
  VW_TRY(call.fields.read("k", request.k));
  VW_TRY(call.fields.read("exact", request.exact));
  if (VW_PLANT("service.exact_ignored")) request.exact = false;
  VW_TRY(call.fields.read("effort", request.effort));
  request.time_limit_ms = VW_PLANT("service.no_default_time_limit") ? 0 : kDefaultTimeLimitMs;
  VW_TRY(read_time_limit(call.fields, request.time_limit_ms));
  VW_TRY(read_include(call.fields, request.include));
  if (std::optional<Json> json = call.fields.take("filter")) {
    VW_ASSIGN(request.filter, to_filter(std::move(*json)));
  }
  VW_TRY(call.fields.finish());

  JsonWriter out(call.memory);
  out.begin_object();
  out.key("results");
  out.begin_list();
  uint64_t returned = 0;
  const TakeHit take = [&](const SearchHit& hit) {
    write_hit(out, hit, request.include);
    ++returned;
    return out.stopped_by() == JsonWriter::Limit::kNone;
  };
  VW_ASSIGN(const SearchResponse response, call.database.search(call.collection, request, take));
  out.end_list();
  out.member("returned", returned);
  out.member("expected", response.expected);
  out.member("exact", response.exact);
  out.member("method", name_of(response.method));
  out.member("stopped_early", response.stopped_early);
  out.member("rows_without_vector", response.rows_without_vector);
  out.member("unknown_fields", response.unknown_fields);
  out.member("seq", response.seq);
  out.end_object();
  return finish(out, "Use a smaller 'k', or leave out vectors or text with 'include'");
}

}  // namespace vw::service
