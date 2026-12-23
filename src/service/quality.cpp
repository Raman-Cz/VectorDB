#include "service/quality.h"

#include <algorithm>
#include <cmath>
#include <random>

#include "base/check.h"
#include "base/plant.h"
#include "service/calls.h"
#include "service/json_writer.h"
#include "service/rows_json.h"
#include "service/schema_json.h"

namespace vw::service {

double recall_of(const SearchResponse& found, const SearchResponse& truth) {
  VW_CHECK(!truth.hits.empty());
  const float last_true_score = truth.hits.back().score;
  const auto correct = std::ranges::count_if(found.hits, [&](const SearchHit& hit) {
    return VW_PLANT("service.equal_score_is_wrong") ? hit.score > last_true_score : hit.score >= last_true_score;
  });
  const auto wanted = static_cast<double>(truth.hits.size());
  return std::min(static_cast<double>(correct) / wanted, 1.0);
}

Range wilson_95(double mean, uint64_t samples) {
  if (samples == 0) return {};
  constexpr double kZ = 1.959964;  // 95% of a normal distribution lies within this many deviations
  const auto n = static_cast<double>(samples);
  const double z2 = kZ * kZ;
  const double middle = (mean + z2 / (2 * n)) / (1 + z2 / n);
  const double half = kZ / (1 + z2 / n) * std::sqrt(mean * (1 - mean) / n + z2 / (4 * n * n));
  return {std::max(0.0, middle - half), std::min(1.0, middle + half)};
}

double lowest_5_percent(std::vector<double> recalls) {
  VW_CHECK(!recalls.empty());
  std::ranges::sort(recalls);
  return recalls[(recalls.size() + 19) / 20 - 1];
}

namespace {

constexpr uint32_t kMaxSamples = 10'000;
constexpr uint32_t kEnoughSamples = 100;
constexpr uint32_t kPage = 10'000;
constexpr uint32_t kDefaultTimeLimitMs = 30'000;

struct Report {
  std::string field;  // the vector field
  uint32_t k = 10;
  bool from_rows = true;        // else the user gave the queries
  std::vector<double> recalls;  // one for each query
  uint64_t graph_searches = 0;  // the others compared every row, so they are right by definition
  uint64_t end_ms = 0;          // on the steady clock
  bool stopped_early = false;   // the time was over, so `recalls` has fewer queries than the user asked for
};

// The rest of the time. 0 means that the report must end now.
uint32_t time_left(const Call& call, Report& report) {
  const uint64_t now = call.env.clock.steady_ms();
  const uint64_t left = now < report.end_ms ? report.end_ms - now : 0;
  if (left > 0) return static_cast<uint32_t>(std::min<uint64_t>(left, UINT32_MAX));
  report.stopped_early = true;
  return 0;
}

Status stopped() { return {Code::kResourceExhausted, "the program stops, so the report is not complete"}; }

// About `wanted` ids, spread evenly over all ids in their order. It walks through all ids, because
// the engine has no way to jump to row number n. If the time ends first, there is no sample: the first
// rows alone could be of one kind.
Result<std::vector<std::string>> sample_ids(const Call& call, uint32_t wanted, Report& report) {
  std::vector<std::string> ids;
  ListRequest request;
  request.limit = kPage;
  uint64_t passed = 0;  // rows of the pages before
  while (true) {
    if (call.stopper.stopped()) return stopped();
    if (time_left(call, report) == 0) return std::vector<std::string>();
    VW_ASSIGN(ListResult page, call.database.list(call.collection, request));
    // Sample number i is row number i * total / wanted.
    const uint64_t total = page.total;
    while (ids.size() < wanted) {
      const uint64_t position = total <= wanted ? ids.size() : ids.size() * total / wanted;
      if (position < passed || position - passed >= page.rows.size()) break;
      ids.push_back(std::move(page.rows[position - passed].id));
    }
    passed += page.rows.size();
    if (!page.next) return ids;
    request.after = std::move(*page.next);
  }
}

// Nothing if the row or its vector is gone.
Result<std::optional<Floats>> stored_vector(const Call& call, const std::string& id, const std::string& field) {
  VW_ASSIGN(GetResult found, call.database.get(call.collection, {id}, {true, false, false}));
  if (found.rows.empty()) return std::optional<Floats>();
  const auto vector = found.rows.front().vectors.find(field);
  if (vector == found.rows.front().vectors.end()) return std::optional<Floats>();
  return std::optional<Floats>(std::move(vector->second));
}

// Writes between the two searches can only lower the result: a new row can be a true hit that the
// first search could not know.
Status compare(const Call& call, Floats query, Report& report) {
  if (call.stopper.stopped()) return stopped();
  SearchRequest request;
  request.time_limit_ms = time_left(call, report);
  if (report.stopped_early) return {};
  request.vector = std::move(query);
  request.vector_field = report.field;
  request.k = report.k;
  VW_ASSIGN(const SearchResponse found, call.database.search(call.collection, request));
  request.exact = true;
  if (VW_PLANT("service.quality_compares_other_k")) request.k = 10;
  request.time_limit_ms = time_left(call, report);
  if (report.stopped_early) return {};
  VW_ASSIGN(const SearchResponse truth, call.database.search(call.collection, request));
  // Without every row, nobody knows the true answer.
  report.stopped_early = found.stopped_early || truth.stopped_early;
  if (report.stopped_early) return {};
  if (truth.hits.empty()) return {};  // no row has this vector, so there is nothing to measure
  report.recalls.push_back(recall_of(found, truth));
  if (VW_PLANT("service.mixed_search_not_counted") ? found.method == Method::kGraph : found.method != Method::kScan) ++report.graph_searches;
  return {};
}

std::string to_json(const Report& report) {
  JsonWriter out;
  out.begin_object();
  if (report.recalls.empty()) {
    for (const char* name : {"recall", "range", "lowest_5_percent"}) {
      out.key(name);
      out.null();
    }
  } else {
    double sum = 0;
    for (const double recall : report.recalls) sum += recall;
    const double mean = sum / static_cast<double>(report.recalls.size());
    const Range range = wilson_95(mean, report.recalls.size());
    out.member("recall", mean);
    out.key("range");
    out.begin_list();
    out.value(range.low);
    out.value(range.high);
    out.end_list();
    out.member("lowest_5_percent", lowest_5_percent(report.recalls));
  }
  out.member("sample_size", uint64_t{report.recalls.size()});
  out.member("enough_data", report.recalls.size() >= kEnoughSamples);
  out.member("stopped_early", report.stopped_early);
  out.member("graph_searches", report.graph_searches);
  out.member("queries_from", report.from_rows ? "stored_rows" : "request");
  out.member("field", report.field);
  out.member("k", uint64_t{report.k});
  out.end_object();
  return out.take();
}

Status compare_queries(const Call& call, JsonList queries, Report& report) {
  for (size_t i = 0; i < queries.size() && !report.stopped_early; ++i) {
    auto* query = std::get_if<Floats>(&queries[i].data);
    if (query == nullptr) return invalid("each query must be a list of numbers");
    VW_TRY(compare(call, std::move(*query), report).with_context("query " + std::to_string(i)));
  }
  return {};
}

Status compare_samples(const Call& call, uint32_t samples, Report& report) {
  VW_ASSIGN(std::vector<std::string> ids, sample_ids(call, samples, report));
  // In a random order, so that a report which ends early has rows from everywhere.
  std::ranges::shuffle(ids, std::mt19937_64(ids.size()));
  for (const std::string& id : ids) {
    if (report.stopped_early) break;
    VW_ASSIGN(std::optional<Floats> query, stored_vector(call, id, report.field));
    if (query) VW_TRY(compare(call, std::move(*query), report));
  }
  return {};
}

// The named field, or the default field of the collection.
Result<std::string> vector_field(const Call& call, const std::optional<std::string>& name) {
  if (!name) return RowReader(call.database, call.collection).default_vector();
  VW_ASSIGN(const CollectionSpec spec, spec_of(call.database, call.collection));
  // Without this check, a typing mistake would look like a field that no row has.
  if (std::ranges::find(spec.vectors, *name, &VectorFieldSpec::name) != spec.vectors.end()) return *name;
  return Status(Code::kNotFound, "there is no vector field " + in_quotes(*name));
}

}  // namespace

CallResult quality(Call& call) {
  std::optional<uint32_t> samples;
  std::optional<JsonList> queries;
  std::optional<std::string> field;
  Report report;
  VW_TRY(call.fields.read("samples", samples));
  VW_TRY(call.fields.read("queries", queries));
  VW_TRY(call.fields.read("field", field));
  VW_TRY(call.fields.read("k", report.k));
  uint32_t limit_ms = kDefaultTimeLimitMs;
  VW_TRY(read_time_limit(call.fields, limit_ms));
  VW_TRY(call.fields.finish());
  if (samples && queries) return invalid("a quality report needs either 'samples' or 'queries'");
  const size_t wanted = queries ? queries->size() : samples.value_or(kEnoughSamples);
  if (wanted == 0) return invalid("a quality report needs at least one sample");
  if (wanted > kMaxSamples) return Status(Code::kTooLarge, "a quality report has at most 10,000 samples");
  const Place place(call.stopper.quality_reports);
  if (!place.taken() && !VW_PLANT("service.every_report_may_run")) {
    return Status(Code::kResourceExhausted, std::to_string(call.stopper.quality_reports.count()) + " quality reports run already. Send the request again later");
  }
  report.end_ms = VW_PLANT("service.quality_without_time_limit") ? UINT64_MAX : call.env.clock.steady_ms() + limit_ms;
  VW_ASSIGN(report.field, vector_field(call, field));
  report.from_rows = !queries;
  VW_TRY(report.from_rows ? compare_samples(call, static_cast<uint32_t>(wanted), report)
                          : compare_queries(call, std::move(*queries), report));
  return to_json(report);
}

}  // namespace vw::service
