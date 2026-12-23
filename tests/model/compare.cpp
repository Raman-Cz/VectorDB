#include "model/compare.h"

#include <algorithm>
#include <cmath>
#include <set>

#include "model/workload.h"

namespace vw::model {
namespace {

using filter::List;
using filter::Object;
using filter::Value;

std::string number(double value) { return describe(Value{value}); }

// Unlike the rule `eq`, a stored 1 must not come back as 1.0.
bool identical(const Value& a, const Value& b) {
  if (a.data.index() != b.data.index()) return false;
  if (const auto* list = std::get_if<List>(&a.data)) {
    const List& other = std::get<List>(b.data);
    return std::equal(list->begin(), list->end(), other.begin(), other.end(), identical);
  }
  if (const auto* object = std::get_if<Object>(&a.data)) {
    const Object& other = std::get<Object>(b.data);
    return std::equal(object->begin(), object->end(), other.begin(), other.end(), [](const auto& x, const auto& y) {
      return x.first == y.first && identical(x.second, y.second);
    });
  }
  return same_value(a, b);
}

bool close(const std::vector<float>& a, const std::vector<float>& b, float slack) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(), [&](float x, float y) { return std::fabs(x - y) <= slack; });
}

template <class Fields>
std::string names_of(const Fields& fields) {
  std::set<std::string> names;
  for (const auto& field : fields) names.insert(field.name);
  std::string all;
  for (const std::string& name : names) all += name + " ";
  return all;
}

struct Place {
  const Candidate* candidate = nullptr;
  uint64_t best = 0;   // the smallest rank that rounding allows
  uint64_t worst = 0;
};

// Every row of one list. A hybrid search also needs the ranks.
std::map<std::string, Place> places_of(const std::vector<Candidate>& side, bool with_ranks) {
  std::map<std::string, Place> places;
  for (const Candidate& own : side) {
    Place place{&own, 1, 1};
    if (!with_ranks) {
      places[own.id] = place;
      continue;
    }
    for (const Candidate& other : side) {
      if (&other == &own) continue;
      const bool twins = own.twin == other.twin;
      const double slack = own.slack + other.slack;
      const bool before = twins ? other.id < own.id : other.score > own.score + slack;
      const bool near = !twins && std::fabs(other.score - own.score) <= slack;
      if (before) ++place.best;
      if (before || near) ++place.worst;
    }
    places[own.id] = place;
  }
  return places;
}

class SearchComparison {
 public:
  SearchComparison(const SearchAnswer& want, const SearchRequest& request, const ModelCollection& collection,
                   const SearchResponse& got)
      : want_(want), request_(request), collection_(collection), got_(got), hybrid_(want.by_vector && want.by_text) {}

  std::string run() {
    std::string text = counts();
    for (size_t i = 0; i < got_.hits.size() && text.empty(); ++i) text = one_hit(i);
    if (text.empty() && got_.exact) text = left_out();
    return text;
  }

 private:
  static constexpr double kFusedSlack = 1e-7;

  std::string counts() const {
    const bool stopped = got_.stopped_early;
    if (stopped && request_.time_limit_ms == 0) return "stopped_early without a time limit";
    if (stopped && got_.exact) return "stopped_early, but exact is true";
    if (!stopped && !got_.exact && (request_.exact || !request_.vector)) return "exact is false, but it must be true";
    if (!stopped && !got_.exact && got_.method == Method::kScan) return "a complete scan says exact: false";
    if (got_.exact && got_.method != Method::kScan) return "a graph search says exact: true";
    const auto wrong = [&](uint64_t want, uint64_t got) { return stopped ? got > want : got != want; };
    // After a stop it is an upper limit, so nobody reads "all rows are here" from the numbers.
    if (stopped ? got_.expected < want_.expected || got_.expected > request_.k : got_.expected != want_.expected) {
      return "expected is " + std::to_string(got_.expected) + ", not " + std::to_string(want_.expected);
    }
    if (wrong(want_.expected, got_.hits.size())) {
      return std::to_string(got_.hits.size()) + " rows returned, not " + std::to_string(want_.expected);
    }
    if (wrong(want_.rows_without_vector, got_.rows_without_vector)) {
      return "rows_without_vector is " + std::to_string(got_.rows_without_vector) + ", not " +
             std::to_string(want_.rows_without_vector);
    }
    if (!stopped && want_.unknown_fields != got_.unknown_fields) return "unknown_fields is wrong";
    return "";
  }

  std::string one_hit(size_t i) {
    const SearchHit& hit = got_.hits[i];
    const std::string where = "hit " + std::to_string(i) + " (" + hit.row.id + "): ";
    const auto row = collection_.rows.find(hit.row.id);
    if (row == collection_.rows.end()) return where + "this row does not exist";
    if (!seen_.insert(hit.row.id).second) return where + "the row is returned twice";
    if (std::string text = difference_in_row(*row->second, collection_.spec, request_.include, hit.row); !text.empty()) {
      return where + text;
    }
    if (std::string text = own_score(hit, want_.by_vector, vector_places_, hit.vector_score, "vector", true); !text.empty()) {
      return where + text;
    }
    if (std::string text = own_score(hit, want_.by_text, text_places_, hit.text_score, "text", !got_.stopped_early);
        !text.empty()) {
      return where + text;
    }
    if (!hit.vector_score && !hit.text_score) return where + "the row does not match the query and the filter";
    if (hybrid_ && got_.exact) {
      const auto [low, high] = fused_range(hit.row.id);
      if (hit.score < low - kFusedSlack || hit.score > high + kFusedSlack) {
        return where + "fused score " + number(hit.score) + ", not " + number(low) + " to " + number(high);
      }
    }
    if (!hybrid_ && hit.score != (hit.vector_score ? *hit.vector_score : *hit.text_score)) {
      return where + "score and vector_score or text_score differ";
    }
    if (i == 0) return "";
    const SearchHit& previous = got_.hits[i - 1];
    if (previous.score < hit.score) return where + "a better score than the row before it";
    if (previous.score == hit.score && previous.row.id > hit.row.id) return where + "equal scores are not in id order";
    return "";
  }

  // Checks vector_score or text_score of a hit against its list in the model.
  std::string own_score(const SearchHit& hit, const std::optional<std::vector<Candidate>>& side,
                        std::map<std::string, Place>& places, const std::optional<float>& score, const std::string& name,
                        bool compare_value) {
    if (!side) return score ? name + "_score without a " + name + " query" : "";
    if (places.empty()) places = places_of(*side, hybrid_);
    const auto place = places.find(hit.row.id);
    if (place == places.end()) return score ? name + "_score, but this row cannot have one" : "";
    if (!score) {
      if (!hybrid_) return "no " + name + "_score";
      return got_.exact && place->second.worst <= list_size() ? "no " + name + "_score" : "";
    }
    if (hybrid_ && got_.exact && place->second.best > list_size()) return name + "_score of a row outside of its list";
    if (!compare_value) return "";
    const Candidate& want = *place->second.candidate;
    if (std::fabs(static_cast<double>(*score) - want.score) > want.slack) {
      return name + "_score " + number(*score) + ", not " + number(want.score);
    }
    const auto [twin, fresh] = twin_scores_.try_emplace(name + want.twin, *score);
    return fresh || twin->second == *score ? "" : "another " + name + "_score than an equal row";
  }

  std::pair<double, double> fused_range(const std::string& id) {
    double low = 0;
    double high = 0;
    for (std::map<std::string, Place>* places : {&vector_places_, &text_places_}) {
      if (places->empty()) *places = places_of(places == &vector_places_ ? *want_.by_vector : *want_.by_text, true);
      const auto place = places->find(id);
      if (place == places->end()) continue;
      if (place->second.worst <= list_size()) low += 1.0 / static_cast<double>(10 + place->second.worst);
      if (place->second.best <= list_size()) high += 1.0 / static_cast<double>(10 + place->second.best);
    }
    return {low, high};
  }

  // An exact answer must not leave out a better row.
  std::string left_out() {
    if (got_.hits.empty() || got_.hits.size() == want_.matches) return "";
    const SearchHit& last = got_.hits.back();
    if (hybrid_) {
      for (const auto& [id, row] : collection_.rows) {
        if (seen_.contains(id)) continue;
        if (fused_range(id).first > last.score + kFusedSlack) return "row " + id + " is better, but it is missing";
      }
      return "";
    }
    const std::vector<Candidate>& side = want_.by_vector ? *want_.by_vector : *want_.by_text;
    std::map<std::string, std::string> last_twin;  // the returned row with the highest id
    for (const Candidate& row : side) {
      if (seen_.contains(row.id)) last_twin[row.twin] = std::max(last_twin[row.twin], row.id);
    }
    for (const Candidate& row : side) {
      if (seen_.contains(row.id)) continue;
      if (row.score > last.score + row.slack) return "row " + row.id + " is better, but it is missing";
      const auto twin = last_twin.find(row.twin);
      if (twin != last_twin.end() && row.id < twin->second) {
        return "row " + row.id + " has the same score as " + twin->second + " and a smaller id, but it is missing";
      }
    }
    return "";
  }

  uint64_t list_size() const { return std::max<uint64_t>(100, uint64_t{4} * request_.k); }

  const SearchAnswer& want_;
  const SearchRequest& request_;
  const ModelCollection& collection_;
  const SearchResponse& got_;
  const bool hybrid_;
  std::set<std::string> seen_;
  std::map<std::string, Place> vector_places_;
  std::map<std::string, Place> text_places_;
  std::map<std::string, float> twin_scores_;
};

}  // namespace

std::string difference_in_row(const Row& want, const CollectionSpec& spec, const Include& include, const Row& got) {
  if (want.id != got.id) return "id " + got.id + ", not " + want.id;
  const std::map<std::string, std::vector<float>> no_vectors;
  const std::map<std::string, std::string> no_texts;
  const auto& vectors = include.vectors ? want.vectors : no_vectors;
  for (const auto& [name, vector] : vectors) {
    const auto stored = got.vectors.find(name);
    if (stored == got.vectors.end()) return "row " + want.id + " has no vector " + name;
    const VectorFieldSpec* field = find_vector(spec, name);
    const index::Metric metric = field == nullptr ? index::Metric::kDot : field->metric;
    const float slack = metric == index::Metric::kCosine ? 1e-6F : 0;
    if (!close(stored_vector(vector, metric), stored->second, slack)) {
      return "row " + want.id + " has another vector " + name + ": " + describe(got) + ", not " + describe(want);
    }
  }
  if (got.vectors.size() != vectors.size()) return "row " + want.id + " has a vector too many: " + describe(got);
  if (got.texts != (include.texts ? want.texts : no_texts)) {
    return "row " + want.id + " has other texts: " + describe(got) + ", not " + describe(want);
  }
  if (!identical(Value{include.metadata ? want.metadata : Object{}}, Value{got.metadata})) {
    return "row " + want.id + " has other metadata: " + describe(got) + ", not " + describe(want);
  }
  return "";
}

std::string difference_in_spec(const CollectionSpec& want, const CollectionSpec& got) {
  if (want.name != got.name) return "the name is " + got.name;
  if (names_of(want.vectors) != names_of(got.vectors)) return "vector fields: " + names_of(got.vectors);
  for (const VectorFieldSpec& field : want.vectors) {
    const VectorFieldSpec* other = find_vector(got, field.name);
    if (other->dim != field.dim || other->metric != field.metric || other->model != field.model) {
      return "vector field " + field.name + " has another dimension, metric or model";
    }
  }
  if (want.default_vector != got.default_vector) return "the default vector is \"" + got.default_vector + "\"";
  if (std::set(want.texts.begin(), want.texts.end()) != std::set(got.texts.begin(), got.texts.end())) return "text fields differ";
  if (names_of(want.fields) != names_of(got.fields)) return "declared fields: " + names_of(got.fields);
  for (const IndexedFieldSpec& field : want.fields) {
    if (find_field(got, field.name)->type != field.type) return "declared field " + field.name + " has another type";
  }
  return "";
}

std::string difference_in_state(const Model& want, const Dump& got) {
  for (const auto& [name, part] : got.collections) {
    if (!want.collections.contains(name)) return "collection " + name + " should not exist";
  }
  for (const auto& [name, collection] : want.collections) {
    const std::string where = "collection " + name + ": ";
    const auto found = got.collections.find(name);
    if (found == got.collections.end()) return where + "missing";
    const Dump::Part& part = found->second;
    if (std::string text = difference_in_spec(collection.spec, part.stats.spec); !text.empty()) return where + text;
    if (part.stats.rows != collection.rows.size()) {
      return where + "stats say " + std::to_string(part.stats.rows) + " rows, not " + std::to_string(collection.rows.size());
    }
    for (const VectorFieldSpec& field : collection.spec.vectors) {
      const auto with = static_cast<uint64_t>(std::count_if(collection.rows.begin(), collection.rows.end(), [&](const auto& item) {
        return item.second->vectors.contains(field.name);
      }));
      const auto counted = part.stats.rows_with_vector.find(field.name);
      if ((counted == part.stats.rows_with_vector.end() ? 0 : counted->second) != with) {
        return where + "stats give a wrong number of rows with " + field.name;
      }
    }
    if (part.rows_unreadable) continue;
    const Include include{true, !part.texts_unreadable, true};
    size_t at = 0;
    for (const auto& [id, row] : collection.rows) {
      if (at >= part.rows.size()) return where + "row " + id + " is missing";
      if (part.rows[at].id != id) {
        const bool extra = part.rows[at].id < id;
        return where + "row " + (extra ? part.rows[at].id + " should not exist" : id + " is missing");
      }
      if (std::string text = difference_in_row(*row, collection.spec, include, part.rows[at]); !text.empty()) return where + text;
      ++at;
    }
    if (at < part.rows.size()) return where + "row " + part.rows[at].id + " should not exist";
  }
  return "";
}

std::string difference_in_list(const ListAnswer& want, const ListRequest& request, const CollectionSpec& spec,
                               const ListResult& got) {
  if (want.total != got.total) return "total is " + std::to_string(got.total) + ", not " + std::to_string(want.total);
  if (want.rows.size() != got.rows.size()) {
    return std::to_string(got.rows.size()) + " rows, not " + std::to_string(want.rows.size());
  }
  for (size_t i = 0; i < want.rows.size(); ++i) {
    if (std::string text = difference_in_row(*want.rows[i], spec, request.include, got.rows[i]); !text.empty()) return text;
  }
  if (want.next != got.next) return "next is " + got.next.value_or("null") + ", not " + want.next.value_or("null");
  return "";
}

std::string difference_in_search(const SearchAnswer& want, const SearchRequest& request,
                                 const ModelCollection& collection, const SearchResponse& got) {
  return SearchComparison(want, request, collection, got).run();
}

}  // namespace vw::model
