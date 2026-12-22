#include "service/quality.h"

#include <algorithm>
#include <cmath>

#include "base/check.h"
#include "base/plant.h"
#include "service/calls.h"
#include "service/json_writer.h"
#include "service/rows_json.h"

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

struct Results {
  std::vector<double> recalls;  // one for each query
  uint64_t graph_searches = 0;  // the others compared every row, so they are right by definition
};

Status stopped() { return {Code::kResourceExhausted, "the program stops, so the report is not complete"}; }

// About `wanted` ids, spread evenly over all ids in their order. It walks through all ids, because
// the engine has no way to jump to row number n.
Result<std::vector<std::string>> sample_ids(Call& call, uint32_t wanted) {
  std::vector<std::string> ids;
  ListRequest request;
  request.limit = kPage;
  uint64_t passed = 0;  // rows of the pages before
  while (true) {
    if (call.stopper.stopped()) return stopped();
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
Result<std::optional<Floats>> stored_vector(Call& call, const std::string& id, const std::string& field) {
  VW_ASSIGN(GetResult found, call.database.get(call.collection, {id}, {true, false, false}));
  if (found.rows.empty()) return std::optional<Floats>();
  const auto vector = found.rows.front().vectors.find(field);
  if (vector == found.rows.front().vectors.end()) return std::optional<Floats>();
  return std::optional<Floats>(std::move(vector->second));
}

// Writes between the two searches can only lower the result: a new row can be a true hit that the
// first search could not know.
Status compare(Call& call, Floats query, uint32_t k, Results& results) {
  if (call.stopper.stopped()) return stopped();
  SearchRequest request;
  request.vector = std::move(query);
  request.k = k;
  VW_ASSIGN(const SearchResponse found, call.database.search(call.collection, request));
  request.exact = true;
  VW_ASSIGN(const SearchResponse truth, call.database.search(call.collection, request));
  if (truth.hits.empty()) return {};  // no row has this vector, so there is nothing to measure
  results.recalls.push_back(recall_of(found, truth));
  if (found.method != Method::kScan) ++results.graph_searches;
  return {};
}

std::string report(const Results& results, uint32_t k, bool from_rows) {
  JsonWriter out;
  out.begin_object();
  if (results.recalls.empty()) {
    for (const char* name : {"recall", "range", "lowest_5_percent"}) {
      out.key(name);
      out.null();
    }
  } else {
    double sum = 0;
    for (const double recall : results.recalls) sum += recall;
    const double mean = sum / static_cast<double>(results.recalls.size());
    const Range range = wilson_95(mean, results.recalls.size());
    out.member("recall", mean);
    out.key("range");
    out.begin_list();
    out.value(range.low);
    out.value(range.high);
    out.end_list();
    out.member("lowest_5_percent", lowest_5_percent(results.recalls));
  }
  out.member("sample_size", uint64_t{results.recalls.size()});
  out.member("enough_data", results.recalls.size() >= kEnoughSamples);
  out.member("graph_searches", results.graph_searches);
  out.member("queries_from", from_rows ? "stored_rows" : "request");
  out.member("k", uint64_t{k});
  out.end_object();
  return out.take();
}

Status compare_queries(Call& call, JsonList queries, uint32_t k, Results& results) {
  for (size_t i = 0; i < queries.size(); ++i) {
    auto* query = std::get_if<Floats>(&queries[i].data);
    if (query == nullptr) return invalid("each query must be a list of numbers");
    VW_TRY(compare(call, std::move(*query), k, results).with_context("query " + std::to_string(i)));
  }
  return {};
}

Status compare_samples(Call& call, uint32_t samples, uint32_t k, Results& results) {
  RowReader collection(call.database, call.collection);
  VW_ASSIGN(const std::string field, collection.default_vector());
  VW_ASSIGN(const std::vector<std::string> ids, sample_ids(call, samples));
  for (const std::string& id : ids) {
    VW_ASSIGN(std::optional<Floats> query, stored_vector(call, id, field));
    if (query) VW_TRY(compare(call, std::move(*query), k, results));
  }
  return {};
}

}  // namespace

CallResult quality(Call& call) {
  std::optional<uint32_t> samples;
  std::optional<JsonList> queries;
  uint32_t k = 10;
  VW_TRY(call.fields.read("samples", samples));
  VW_TRY(call.fields.read("queries", queries));
  VW_TRY(call.fields.read("k", k));
  VW_TRY(call.fields.finish());
  if (samples && queries) return invalid("a quality report needs either 'samples' or 'queries'");
  const size_t wanted = queries ? queries->size() : samples.value_or(kEnoughSamples);
  if (wanted == 0) return invalid("a quality report needs at least one sample");
  if (wanted > kMaxSamples) return Status(Code::kTooLarge, "a quality report has at most 10,000 samples");
  Results results;
  const bool from_rows = !queries;
  VW_TRY(from_rows ? compare_samples(call, static_cast<uint32_t>(wanted), k, results)
                   : compare_queries(call, std::move(*queries), k, results));
  return report(results, k, from_rows);
}

}  // namespace vw::service
