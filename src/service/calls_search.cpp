// The search call (docs/API.md section 5).
#include "base/plant.h"
#include "service/calls.h"
#include "service/json_writer.h"
#include "service/rows_json.h"

namespace vw::service {
namespace {

// One filter within the limits can take 3 s for a single row, and a user forgets to set a limit.
// So a search always has one.
constexpr uint32_t kDefaultTimeLimitMs = 10'000;

const char* name_of(Method method) {
  switch (method) {
    case Method::kScan: return "scan";
    case Method::kGraph: return "graph";
    case Method::kMixed: return "mixed";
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
  request.text_fields = std::move(text_fields).value_or(std::vector<std::string>());
  return {};
}

Status read_time_limit(Fields& fields, SearchRequest& request) {
  request.time_limit_ms = VW_PLANT("service.no_default_time_limit") ? 0 : kDefaultTimeLimitMs;
  const bool given = fields.has("time_limit_ms");
  VW_TRY(fields.read("time_limit_ms", request.time_limit_ms));
  // For the engine, 0 means no limit.
  if (given && request.time_limit_ms == 0) return invalid("'time_limit_ms' must be at least 1");
  return {};
}

Status add_raw_query(const std::optional<RawVectors>& vectors, SearchRequest& request) {
  if (!vectors) return {};
  if (request.vector) return invalid("the search has two vectors, as JSON and as raw numbers");
  if (vectors->numbers.size() != vectors->dim) return invalid("a search has exactly one raw vector");
  if (!vectors->field.empty() && !request.vector_field.empty()) {
    return invalid("the search names its vector field twice, as JSON and next to the raw numbers");
  }
  request.vector.emplace(vectors->numbers.begin(), vectors->numbers.end());
  if (!vectors->field.empty()) request.vector_field = vectors->field;
  return {};
}

void write_hit(JsonWriter& out, const SearchHit& hit, Include include) {
  out.begin_object();
  write_row(out, hit.row, include);
  out.member("score", hit.score);
  if (hit.vector_score) out.member("vector_score", *hit.vector_score);
  if (hit.text_score) out.member("text_score", *hit.text_score);
  out.end_object();
}

}  // namespace

CallResult search(Call& call) {
  SearchRequest request;
  VW_TRY(call.fields.read("vector", request.vector));
  VW_TRY(call.fields.read("text", request.text));
  VW_TRY(read_names(call.fields, request));
  VW_TRY(call.fields.read("k", request.k));
  VW_TRY(call.fields.read("exact", request.exact));
  VW_TRY(call.fields.read("effort", request.effort));
  VW_TRY(read_time_limit(call.fields, request));
  VW_TRY(read_include(call.fields, request.include));
  if (std::optional<Json> json = call.fields.take("filter")) {
    VW_ASSIGN(request.filter, to_filter(std::move(*json)));
  }
  VW_TRY(call.fields.finish());
  VW_TRY(add_raw_query(call.vectors, request));
  VW_ASSIGN(const SearchResponse response, call.database.search(call.collection, request));

  JsonWriter out;
  out.begin_object();
  out.key("results");
  out.begin_list();
  for (const SearchHit& hit : response.hits) write_hit(out, hit, request.include);
  out.end_list();
  out.member("returned", uint64_t{response.hits.size()});
  out.member("expected", response.expected);
  out.member("exact", response.exact);
  out.member("method", name_of(response.method));
  out.member("stopped_early", response.stopped_early);
  out.member("rows_without_vector", response.rows_without_vector);
  out.member("unknown_fields", response.unknown_fields);
  out.member("seq", response.seq);
  out.end_object();
  return out.take();
}

}  // namespace vw::service
