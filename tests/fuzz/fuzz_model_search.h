// The model for list and search: which requests are wrong, and what a correct answer looks like.
#pragma once

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "base/check.h"
#include "fuzz_calls.h"
#include "fuzz_model.h"
#include "text/text.h"

namespace vw::fuzz {

inline void collect_fields(const filter::Filter& filter, std::set<std::string>& fields) {
  if (filter.op < filter::Op::kAnd) fields.insert(filter.field);
  for (const filter::Filter& child : filter.children) collect_fields(child, fields);
}
inline std::set<std::string> filter_fields(const filter::Filter& filter) {
  std::set<std::string> fields;
  collect_fields(filter, fields);
  return fields;
}

inline Mistakes check_list(const Collection* collection, const ListRequest& request) {
  Mistakes out;
  out.add(collection == nullptr, Code::kNotFound);
  out.add(request.limit == 0, Code::kInvalidArgument);
  out.add(request.limit > 10'000, Code::kTooLarge);
  if (request.filter) out.add(filter_mistakes(*request.filter));
  const bool names_vector = collection != nullptr && !request.missing_vector.empty();
  if (names_vector) out.add(named(collection->spec.vectors, request.missing_vector) == nullptr, Code::kNotFound);
  return out;
}

// --- Search ---
inline SearchRequest random_search(Calls& calls, Chooser& choose, const Collection* collection) {
  SearchRequest out;
  uint32_t dim = 3;
  if (choose.one_in(3)) out.vector_field = calls.vector_field();
  if (collection != nullptr) {
    const std::string& name = out.vector_field.empty() ? collection->spec.default_vector : out.vector_field;
    if (const VectorFieldSpec* field = named(collection->spec.vectors, name)) dim = field->dim;
  }
  const size_t kind = calls.rarely() ? 3 : choose.pick(3);
  if (kind == 0 || kind == 2) out.vector = calls.vector(dim);
  if (kind == 1 || kind == 2) out.text = calls.text();
  if (choose.one_in(3)) out.text_fields.push_back(calls.text_field());
  if (choose.one_in(2)) out.filter = choose.filter();
  static const std::array<uint32_t, 4> kBadCounts = {0, 1000, 1001, UINT32_MAX};
  static const std::array<uint32_t, 4> kEfforts = {9, 10, 4096, 4097};
  out.k = calls.rarely() ? choose.any_of(kBadCounts) : 1 + static_cast<uint32_t>(choose.pick(12));
  if (calls.rarely()) out.effort = choose.any_of(kEfforts);
  out.exact = choose.one_in(2);
  out.time_limit_ms = choose.one_in(8) ? 1 : 0;  // the simulated clock stands still, so nothing stops
  out.include = {true, true, true};
  return out;
}

inline const VectorFieldSpec* searched_field(const Collection& collection, const SearchRequest& request) {
  return named(collection.spec.vectors, request.vector_field.empty() ? collection.spec.default_vector : request.vector_field);
}

inline Mistakes check_search(const Collection* collection, const SearchRequest& request) {
  Mistakes out;
  out.add(!request.vector && !request.text, Code::kInvalidArgument);
  out.add(request.k == 0 || request.effort < 10 || request.effort > 4096, Code::kInvalidArgument);
  out.add(request.k > 1000, Code::kTooLarge);
  if (request.text) out.add(!valid_utf8(*request.text) || text::words_of(*request.text).empty(), Code::kInvalidArgument);
  if (request.filter) out.add(filter_mistakes(*request.filter));
  out.add(collection == nullptr, Code::kNotFound);
  if (collection == nullptr) return out;
  const VectorFieldSpec* field = searched_field(*collection, request);
  out.add(field == nullptr && !request.vector_field.empty(), Code::kNotFound);
  out.add(field == nullptr && request.vector, Code::kInvalidArgument);  // there is no default
  if (field != nullptr && request.vector) out.add(vector_mistakes(*field, *request.vector));
  for (const std::string& name : request.text_fields) out.add(!contains(collection->spec.texts, name), Code::kNotFound);
  out.add(request.text && collection->spec.texts.empty(), Code::kInvalidArgument);
  return out;
}

// True if the row holds a word of the query in a searched field.
inline bool has_word(const Collection& collection, const SearchRequest& request, const Row& row) {
  const std::vector<std::string> wanted = text::words_of(*request.text);
  for (const auto& [name, text] : row.texts) {
    if (!request.text_fields.empty() && !contains(request.text_fields, name)) continue;
    if (!contains(collection.spec.texts, name)) continue;
    for (const std::string& word : text::words_of(text)) {
      if (contains(wanted, word)) return true;
    }
  }
  return false;
}

inline std::vector<std::string> unknown_names(const Collection& collection, const filter::Filter& filter) {
  std::vector<std::string> out;
  for (const std::string& name : filter_fields(filter)) {
    const auto has = [&](const auto& row) { return row.second.metadata.contains(name); };
    if (named(collection.spec.fields, name) == nullptr && std::ranges::none_of(collection.rows, has)) out.push_back(name);
  }
  return out;
}

// Each vector score is right, and no row outside of the answer is better than the last hit.
inline void compare_vector_scores(const VectorFieldSpec& field, const std::vector<float>& query,
                                  const std::map<std::string, const Row*>& possible, const SearchRequest& request, const SearchResponse& found) {
  std::set<std::string> hits;
  for (const SearchHit& hit : found.hits) {
    hits.insert(hit.row.id);
    if (!hit.vector_score) continue;
    const std::vector<float>& vector = possible.at(hit.row.id)->vectors.at(field.name);
    const double difference = std::abs(static_cast<double>(*hit.vector_score) - score_of(field.metric, query, vector));
    VW_CHECK(difference <= score_error(field.metric, query, vector));
  }
  if (request.text || found.hits.empty() || !found.exact) return;
  const double last = static_cast<double>(found.hits.back().score);
  const std::string& last_id = found.hits.back().row.id;
  const std::vector<float>& last_vector = possible.at(last_id)->vectors.at(field.name);
  for (const auto& [id, row] : possible) {
    const auto vector = row->vectors.find(field.name);
    if (hits.contains(id) || vector == row->vectors.end()) continue;
    if (vector->second == last_vector) VW_CHECK(id > last_id);  // the same score, so the id decides
    VW_CHECK(score_of(field.metric, query, vector->second) <= last + 2 * score_error(field.metric, query, vector->second));
  }
}

inline void compare_search(const Collection& collection, const SearchRequest& request, const SearchResponse& found) {
  const VectorFieldSpec* field = request.vector ? searched_field(collection, request) : nullptr;
  std::map<std::string, const Row*> possible;
  uint64_t without_vector = 0;
  for (const auto& [id, row] : collection.rows) {
    if (request.filter && !rules::passes(*request.filter, row.metadata)) continue;
    const bool by_vector = field != nullptr && row.vectors.contains(field->name);
    if (field != nullptr && !by_vector) ++without_vector;
    if (by_vector || (request.text && has_word(collection, request, row))) possible[id] = &row;
  }
  VW_CHECK(!found.stopped_early && found.rows_without_vector == without_vector);
  VW_CHECK(found.expected == std::min<uint64_t>(request.k, possible.size()));
  VW_CHECK(found.hits.size() <= found.expected && (!found.exact || found.hits.size() == found.expected));
  VW_CHECK(found.exact || !request.exact);
  for (const SearchHit& hit : found.hits) VW_CHECK(possible.contains(hit.row.id) && std::isfinite(hit.score));
  const auto wrong_order = [](const SearchHit& a, const SearchHit& b) {
    return a.score < b.score || (a.score == b.score && a.row.id >= b.row.id);
  };
  VW_CHECK(std::ranges::adjacent_find(found.hits, wrong_order) == found.hits.end());
  VW_CHECK(found.unknown_fields == (request.filter ? unknown_names(collection, *request.filter) : std::vector<std::string>()));
  if (field != nullptr) compare_vector_scores(*field, stored_vector(*field, *request.vector), possible, request, found);
}

}  // namespace vw::fuzz
