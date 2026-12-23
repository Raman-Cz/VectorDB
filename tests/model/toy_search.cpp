// Filters, lists and searches of the toy engine.
#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>

#include "base/plant.h"
#include "model/toy_state.h"
#include "model/words.h"

namespace vw::toy {
namespace {

using filter::Filter;
using filter::List;
using filter::Object;
using filter::Op;
using filter::Value;

enum class Order { kLess, kEqual, kGreater, kNone };

Order order_of_numbers(double a, double b) {
  return a < b ? Order::kLess : a > b ? Order::kGreater : Order::kEqual;
}

Order compare_int_float(int64_t a, double b) {
  const auto rounded = static_cast<double>(a);
  if (rounded != b) return order_of_numbers(rounded, b);
  if (b >= 9223372036854775808.0) return Order::kLess;  // only the float can be that large
  const auto exact = static_cast<int64_t>(b);
  return a < exact ? Order::kLess : a > exact ? Order::kGreater : Order::kEqual;
}

Order reversed(Order order) {
  return order == Order::kLess ? Order::kGreater : order == Order::kGreater ? Order::kLess : order;
}

Order order_between(const Value& a, const Value& b) {
  return std::visit(
      [](const auto& x, const auto& y) -> Order {
        using X = std::decay_t<decltype(x)>;
        using Y = std::decay_t<decltype(y)>;
        if constexpr (std::is_same_v<X, std::string> && std::is_same_v<Y, std::string>) {
          const int order = x.compare(y);
          return order < 0 ? Order::kLess : order > 0 ? Order::kGreater : Order::kEqual;
        } else if constexpr (std::is_same_v<X, int64_t> && std::is_same_v<Y, int64_t>) {
          return x < y ? Order::kLess : x > y ? Order::kGreater : Order::kEqual;
        } else if constexpr (std::is_same_v<X, double> && std::is_same_v<Y, double>) {
          return order_of_numbers(x, y);
        } else if constexpr (std::is_same_v<X, int64_t> && std::is_same_v<Y, double>) {
          return compare_int_float(x, y);
        } else if constexpr (std::is_same_v<X, double> && std::is_same_v<Y, int64_t>) {
          return reversed(compare_int_float(y, x));
        } else {
          return Order::kNone;
        }
      },
      a.data, b.data);
}

bool alike(const Value& a, const Value& b) {
  if (order_between(a, b) == Order::kEqual) return true;
  if (a.data.index() != b.data.index()) return false;
  if (std::holds_alternative<std::nullptr_t>(a.data)) return true;
  if (std::holds_alternative<bool>(a.data)) return std::get<bool>(a.data) == std::get<bool>(b.data);
  if (std::holds_alternative<List>(a.data)) {
    const List& x = std::get<List>(a.data);
    const List& y = std::get<List>(b.data);
    if (x.size() != y.size()) return false;
    for (size_t i = 0; i < x.size(); ++i) {
      if (!alike(x[i], y[i])) return false;
    }
    return true;
  }
  if (std::holds_alternative<Object>(a.data)) {
    const Object& x = std::get<Object>(a.data);
    const Object& y = std::get<Object>(b.data);
    if (x.size() != y.size()) return false;
    for (const auto& [key, value] : x) {
      const auto other = y.find(key);
      if (other == y.end() || !alike(value, other->second)) return false;
    }
    return true;
  }
  return false;
}

struct Scored {
  const Row* row;
  float score;
};

void sort_best_first(std::vector<Scored>& hits) {
  const bool wrong_ties = VW_PLANT("model.ties_by_arrival");
  std::stable_sort(hits.begin(), hits.end(), [&](const Scored& a, const Scored& b) {
    if (a.score != b.score) return a.score > b.score;
    return !wrong_ties && a.row->id < b.row->id;
  });
}

float score_of(const std::vector<float>& row, const std::vector<float>& query, index::Metric metric) {
  float sum = 0;
  for (size_t i = 0; i < row.size(); ++i) {
    const float gap = row[i] - query[i];
    sum += metric == index::Metric::kL2 ? gap * gap : row[i] * query[i];
  }
  return metric == index::Metric::kL2 ? -std::sqrt(sum) : sum;
}

std::vector<Scored> score_text(const Collection& collection, const std::vector<const Row*>& allowed,
                               const SearchRequest& request) {
  std::vector<std::string> query = model::words_in(*request.text);
  std::sort(query.begin(), query.end());
  query.erase(std::unique(query.begin(), query.end()), query.end());
  std::map<const Row*, float> scores;
  const std::vector<std::string>& fields = request.text_fields.empty() ? collection.spec.texts : request.text_fields;
  for (const std::string& field : fields) {
    std::map<const Row*, std::map<std::string, int>> counts;
    std::map<const Row*, int> lengths;
    int total = 0;
    for (const Row& row : collection.rows) {
      if (!row.texts.contains(field)) continue;
      lengths[&row] = 0;
      for (const std::string& word : model::words_in(row.texts.at(field))) {
        ++counts[&row][word];
        ++lengths[&row];
        ++total;
      }
    }
    const auto rows = static_cast<float>(lengths.size());
    const float average = static_cast<float>(total) / std::max(rows, 1.0F);
    for (const std::string& word : query) {
      const auto with = static_cast<float>(
          std::count_if(counts.begin(), counts.end(), [&](const auto& item) { return item.second.contains(word); }));
      const float weight = std::log(1.0F + (rows - with + 0.5F) / (with + 0.5F));
      for (const Row* row : allowed) {
        if (!counts.contains(row) || !counts[row].contains(word)) continue;
        const auto count = static_cast<float>(counts[row][word]);
        const float norm = 0.25F + 0.75F * static_cast<float>(lengths[row]) / average;
        scores[row] += weight * (count * 2.2F) / (count + 1.2F * norm);
      }
    }
  }
  std::vector<Scored> hits;
  for (const auto& [row, score] : scores) hits.push_back({row, score});
  sort_best_first(hits);
  return hits;
}

void find_unknown_fields(const Collection& collection, const Filter& filter, std::vector<std::string>& unknown) {
  for (const Filter& child : filter.children) find_unknown_fields(collection, child, unknown);
  if (filter.op == Op::kAnd || filter.op == Op::kOr || filter.op == Op::kNot) return;
  for (const IndexedFieldSpec& field : collection.spec.fields) {
    if (field.name == filter.field) return;
  }
  for (const Row& row : collection.rows) {
    if (row.metadata.contains(filter.field)) return;
  }
  if (std::find(unknown.begin(), unknown.end(), filter.field) == unknown.end()) unknown.push_back(filter.field);
  std::sort(unknown.begin(), unknown.end());
}

}  // namespace

std::vector<float> prepare(const std::vector<float>& vector, index::Metric metric) {
  if (metric != index::Metric::kCosine) return vector;
  double squares = 0;
  for (const float number : vector) squares += static_cast<double>(number) * number;
  std::vector<float> unit = vector;
  for (float& number : unit) number = static_cast<float>(number / std::sqrt(squares));
  return unit;
}

bool accepted_by(const Filter& filter, const Object& metadata) {
  const auto found = metadata.find(filter.field);
  const bool exists = found != metadata.end();
  const auto any_value = [&](const std::function<bool(const Value&)>& rule) {
    return std::any_of(filter.values.begin(), filter.values.end(), rule);
  };
  const auto order = [&] { return exists ? order_between(found->second, filter.values.at(0)) : Order::kNone; };
  switch (filter.op) {
    case Op::kAnd:
      for (const Filter& child : filter.children) {
        if (!accepted_by(child, metadata)) return false;
      }
      return true;
    case Op::kOr:
      for (const Filter& child : filter.children) {
        if (accepted_by(child, metadata)) return true;
      }
      return false;
    case Op::kNot: return !accepted_by(filter.children.at(0), metadata);
    case Op::kEq:
    case Op::kIn:
      if (!exists && VW_PLANT("model.filter_ignores_null")) {
        return any_value([](const Value& v) { return std::holds_alternative<std::nullptr_t>(v.data); });
      }
      return exists && any_value([&](const Value& v) { return alike(found->second, v); });
    case Op::kNe: return !exists || !alike(found->second, filter.values.at(0));
    case Op::kLt: return order() == Order::kLess;
    case Op::kLte: return order() == Order::kLess || order() == Order::kEqual;
    case Op::kGt: return order() == Order::kGreater;
    case Op::kGte: return order() == Order::kGreater || order() == Order::kEqual;
    case Op::kExists: return exists && !std::holds_alternative<std::nullptr_t>(found->second.data);
    case Op::kContains: {
      if (!exists || !std::holds_alternative<List>(found->second.data)) return false;
      const List& list = std::get<List>(found->second.data);
      return std::any_of(list.begin(), list.end(), [&](const Value& item) { return alike(item, filter.values.at(0)); });
    }
  }
  return false;
}

Row copy_parts(const Row& row, const Include& include) {
  Row copy;
  copy.id = row.id;
  if (include.vectors) copy.vectors = row.vectors;
  if (include.texts) copy.texts = row.texts;
  if (include.metadata) copy.metadata = row.metadata;
  return copy;
}

ListResult list(const Collection& collection, const ListRequest& request) {
  std::vector<const Row*> found;
  for (const Row& row : collection.rows) {
    if (request.filter && !accepted_by(*request.filter, row.metadata)) continue;
    if (!request.missing_vector.empty() && row.vectors.contains(request.missing_vector)) continue;
    found.push_back(&row);
  }
  std::sort(found.begin(), found.end(), [](const Row* a, const Row* b) { return a->id < b->id; });
  ListResult result;
  result.total = found.size();
  std::erase_if(found, [&](const Row* row) { return !request.after.empty() && row->id <= request.after; });
  const bool more = found.size() > request.limit;
  if (more) found.resize(request.limit);
  for (const Row* row : found) result.rows.push_back(copy_parts(*row, request.include));
  if (more) result.next = found.back()->id;
  if (VW_PLANT("model.total_of_one_page")) result.total = result.rows.size();
  return result;
}

SearchResponse search(const Collection& collection, const SearchRequest& request, Clock& clock) {
  SearchResponse response;
  const auto time = [&] { return VW_PLANT("model.wall_clock_for_limits") ? clock.wall_ms() : clock.steady_ms(); };
  const uint64_t start = time();
  std::vector<const Row*> allowed;
  for (const Row& row : collection.rows) {
    if (request.time_limit_ms > 0 && time() - start >= request.time_limit_ms) {
      response.stopped_early = true;
      response.exact = false;
      break;
    }
    if (!request.filter || accepted_by(*request.filter, row.metadata)) allowed.push_back(&row);
  }
  if (request.filter) find_unknown_fields(collection, *request.filter, response.unknown_fields);

  std::map<const Row*, SearchHit> hits;
  const size_t list_size = std::max<size_t>(100, size_t{4} * request.k);
  const bool hybrid = request.vector.has_value() && request.text.has_value();
  const float first_rank = VW_PLANT("model.ranks_from_zero") ? 10.0F : 11.0F;
  std::map<const Row*, bool> either;
  const auto add_side = [&](std::vector<Scored>& side, std::optional<float> SearchHit::*own_score) {
    for (const Scored& scored : side) either[scored.row] = true;
    if (hybrid && side.size() > list_size) side.resize(list_size);
    for (size_t i = 0; i < side.size(); ++i) {
      SearchHit& hit = hits[side[i].row];
      hit.*own_score = side[i].score;
      hit.score += hybrid ? 1.0F / (first_rank + static_cast<float>(i)) : side[i].score;
    }
  };
  if (request.vector) {
    const std::string& name = request.vector_field.empty() ? collection.spec.default_vector : request.vector_field;
    index::Metric metric = index::Metric::kCosine;
    for (const VectorFieldSpec& field : collection.spec.vectors) {
      if (field.name == name) metric = field.metric;
    }
    const std::vector<float> query = prepare(*request.vector, metric);
    std::vector<Scored> side;
    for (const Row* row : allowed) {
      if (!row->vectors.contains(name)) {
        ++response.rows_without_vector;
      } else {
        side.push_back({row, score_of(row->vectors.at(name), query, metric)});
      }
    }
    sort_best_first(side);
    add_side(side, &SearchHit::vector_score);
  }
  if (request.text) {
    std::vector<Scored> side = score_text(collection, allowed, request);
    add_side(side, &SearchHit::text_score);
  }
  std::vector<Scored> order;
  for (const auto& [row, hit] : hits) order.push_back({row, hit.score});
  sort_best_first(order);
  if (order.size() > request.k) order.resize(request.k);
  for (const Scored& scored : order) {
    SearchHit hit = hits[scored.row];
    hit.row = copy_parts(*scored.row, request.include);
    response.hits.push_back(std::move(hit));
  }
  response.expected = std::min<uint64_t>(request.k, response.stopped_early ? collection.rows.size() : either.size());
  if (VW_PLANT("model.expected_too_low_after_stop")) response.expected = std::min<uint64_t>(request.k, either.size());
  if (VW_PLANT("model.expected_without_filter")) response.expected = std::min<uint64_t>(request.k, collection.rows.size());
  return response;
}

}  // namespace vw::toy
