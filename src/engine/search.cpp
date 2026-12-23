// One search from the request to the answer. The meaning of each field of the answer: docs/API.md
// section 5.
#include <algorithm>

#include "base/plant.h"
#include "base/utf8.h"
#include "engine/best_rows.h"
#include "engine/search_sides.h"

namespace vw {
namespace {

constexpr uint32_t kMaxK = 1000;
constexpr uint32_t kMinEffort = 10;
constexpr uint32_t kMaxEffort = 4096;
constexpr uint32_t kMinSide = 100;  // rows that each side of a hybrid search gives, at least
constexpr double kRankOffset = 60;

Status plan_vector(const store::Schema& schema, const SearchRequest& request, SearchPlan& plan) {
  const store::VectorField* field = nullptr;
  if (!request.vector_field.empty()) {  // also without a vector, because a wrong name is a mistake
    VW_ASSIGN(field, vector_field_named(schema, request.vector_field));
  }
  if (!request.vector) return {};
  if (field == nullptr) {
    const auto is_default = [&](const store::VectorField& f) { return f.id == schema.default_vector; };
    const auto found = std::find_if(schema.vectors.begin(), schema.vectors.end(), is_default);
    if (found == schema.vectors.end()) return invalid("the collection has no default vector field, so name one");
    field = &*found;
  }
  auto query = index::prepare_vector(*request.vector, field->dim, metric_of(*field));
  if (!query.ok()) return query.status().with_context("vector field " + field->name);
  plan.vector_field = field;
  plan.query = std::move(query).value();
  return {};
}

Status plan_text(const store::Schema& schema, const SearchRequest& request, SearchPlan& plan) {
  for (const std::string& name : request.text_fields) {
    const store::TextField* field = field_named(schema.texts, name);
    if (field == nullptr) return {Code::kNotFound, "there is no text field " + name};
    plan.text_fields.push_back(field->id);
  }
  if (!request.text) return {};
  if (!valid_utf8(*request.text)) return invalid("the text is not valid UTF-8");
  plan.words = text::words_of(*request.text);
  if (plan.words.empty()) return invalid("the text has no word to search for");
  if (request.text_fields.empty()) {
    for (const store::TextField& field : schema.texts) plan.text_fields.push_back(field.id);
  }
  if (plan.text_fields.empty()) return invalid("the collection has no text field");
  std::sort(plan.text_fields.begin(), plan.text_fields.end());
  plan.text_fields.erase(std::unique(plan.text_fields.begin(), plan.text_fields.end()), plan.text_fields.end());
  return {};
}

Result<SearchPlan> plan_search(const store::Schema& schema, const SearchRequest& request) {
  if (!request.vector && !request.text) return invalid("a search needs a vector, a text or both");
  if (request.k == 0) return invalid("k must be at least 1");
  if (request.k > kMaxK) return Status(Code::kTooLarge, "k must be at most 1,000");
  if (request.effort < kMinEffort || request.effort > kMaxEffort) return invalid("effort must be 10 to 4,096");
  SearchPlan plan;
  VW_TRY(plan_vector(schema, request, plan));
  VW_TRY(plan_text(schema, request, plan));
  plan.k = request.k;
  if (request.vector && request.text && !VW_PLANT("engine.hybrid_sides_too_short")) plan.k = std::max(kMinSide, 4 * request.k);
  plan.effort = request.effort;
  plan.exact = request.exact;
  return plan;
}

// One row of the answer.
struct Found {
  RowPlace place;
  float score = 0;
  std::optional<float> vector_score;
  std::optional<float> text_score;
};

// Gives each row 1 / (60 + rank) for each side that has it. Ranks start at 1.
std::vector<Found> fuse(const std::vector<RankedRow>& by_vector, const std::vector<RankedRow>& by_text) {
  struct Part {
    Found row;
    double sum;
  };
  std::vector<Part> parts;
  const size_t first_rank = VW_PLANT("engine.ranks_start_at_zero") ? 0 : 1;
  const auto share = [&](size_t i) { return 1.0 / (kRankOffset + static_cast<double>(i + first_rank)); };
  for (size_t i = 0; i < by_vector.size(); ++i) parts.push_back({{by_vector[i].place, 0, by_vector[i].score, {}}, share(i)});
  for (size_t i = 0; i < by_text.size(); ++i) parts.push_back({{by_text[i].place, 0, {}, by_text[i].score}, share(i)});
  // The two parts of one row come together, the vector part first.
  std::stable_sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) {
    return std::pair(a.row.place.source, a.row.place.row) < std::pair(b.row.place.source, b.row.place.row);
  });
  std::vector<Found> out;
  double sum = 0;
  for (const Part& part : parts) {
    const bool same_row = !out.empty() && out.back().place.source == part.row.place.source && out.back().place.row == part.row.place.row;
    sum = same_row ? sum + part.sum : part.sum;
    if (same_row) {
      out.back().text_score = part.row.text_score;
    } else {
      out.push_back(part.row);
    }
    out.back().score = static_cast<float>(sum);
  }
  return out;
}

// How many rows could be hits. If a stop left something out, this is an upper limit from the totals:
// then nobody reads "all rows are here" from the two numbers.
uint64_t possible_hits(const CollectionView& view, const SearchPlan& plan, bool complete, const VectorSide& by_vector,
                       const TextSide& by_text) {
  if (!complete && !VW_PLANT("engine.expected_too_low_after_stop")) {
    if (plan.vector_field != nullptr && plan.words.empty()) {
      const auto with_vector = view.totals.vectors.find(plan.vector_field->id);
      return with_vector == view.totals.vectors.end() ? 0 : with_vector->second;
    }
    return view.totals.rows;
  }
  uint64_t total = 0;
  for (const Bitmap& rows : by_vector.possible) total += rows.count();
  for (size_t i = 0; i < by_text.possible.size(); ++i) {
    by_text.possible[i].for_each([&](uint32_t row) {
      const bool counted = !by_vector.possible.empty() && row < by_vector.possible[i].size() && by_vector.possible[i].test(row);
      total += counted ? 0U : 1U;
    });
  }
  return total;
}

std::function<bool()> time_limit(Clock& clock, uint32_t limit_ms) {
  if (limit_ms == 0) return {};
  return [&clock, end = clock.steady_ms() + limit_ms] { return clock.steady_ms() >= end; };
}

}  // namespace

Result<SearchResponse> search_rows(const Snapshot& snapshot, const std::string& collection,
                                   const SearchRequest& request, Clock& clock, const TakeHit& take) {
  VW_ASSIGN(const CollectionView* found_view, snapshot.collection(collection));
  const CollectionView& view = *found_view;
  VW_ASSIGN(const SearchPlan plan, plan_search(*view.schema, request));
  const std::function<bool()> should_stop = time_limit(clock, request.time_limit_ms);
  VW_ASSIGN(const Matching rows, match_rows(view, snapshot.seq, request.filter, should_stop));
  VectorSide by_vector;
  TextSide by_text;
  if (plan.vector_field != nullptr) {
    VW_ASSIGN(by_vector, search_by_vector(view, plan, rows, should_stop));
  }
  if (!plan.words.empty()) {
    VW_ASSIGN(by_text, search_by_text(view, plan, rows, should_stop));
  }

  SearchResponse response;
  response.seq = snapshot.seq;
  UnknownFields unknown;
  if (request.filter) unknown = unknown_fields(view, rows, *request.filter, should_stop);
  response.unknown_fields = std::move(unknown.names);
  // The hits can be complete although the names are not. Then "stopped" still is the careful answer.
  response.stopped_early = rows.stopped || by_vector.stopped || by_text.stopped || unknown.stopped;
  response.exact = !by_vector.used_graph && (!response.stopped_early || VW_PLANT("engine.stopped_answer_is_exact"));
  if (by_vector.used_graph) response.method = by_vector.used_scan ? Method::kMixed : Method::kGraph;
  response.rows_without_vector = by_vector.without_vector;
  const bool counts_complete = !rows.stopped && !by_text.stopped;
  response.expected = std::min<uint64_t>(request.k, possible_hits(view, plan, counts_complete, by_vector, by_text));

  std::vector<Found> found;
  if (plan.vector_field != nullptr && !plan.words.empty()) {
    found = fuse(by_vector.best, by_text.best);
  } else {
    for (const RankedRow& row : by_vector.best) found.push_back({row.place, row.score, row.score, {}});
    for (const RankedRow& row : by_text.best) found.push_back({row.place, row.score, {}, row.score});
  }
  auto best = best_rows<Found>(request.k, [&](const Found& f) { return view.sources[f.place.source]->id(f.place.row); });
  for (const Found& row : found) best.add(row);
  AnswerSize size;
  for (const Found& row : best.take()) {
    VW_ASSIGN(Row content, read_row(view, row.place, request.include));
    SearchHit hit{std::move(content), row.score, row.vector_score, row.text_score};
    if (take) {
      if (!take(std::move(hit))) break;
      continue;
    }
    if (!size.add(hit.row)) return Status(Code::kTooLarge, "the hits take more than 64 MiB. Ask for fewer hits, or for fewer parts of each row");
    response.hits.push_back(std::move(hit));
  }
  return response;
}

}  // namespace vw
