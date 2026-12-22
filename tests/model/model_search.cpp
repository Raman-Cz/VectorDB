// Filters, lists and searches of the model.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>

#include "model/model.h"
#include "model/words.h"

namespace vw::model {
namespace {

using filter::Filter;
using filter::List;
using filter::Object;
using filter::Op;
using filter::Value;

// Compares a 64-bit integer with a float without any rounding.
int compare_exact(int64_t a, double b) {
  if (b >= 9223372036854775808.0) return -1;
  if (b < -9223372036854775808.0) return 1;
  const double whole = std::trunc(b);
  const auto cut = static_cast<int64_t>(whole);
  if (a != cut) return a < cut ? -1 : 1;
  const double rest = b - whole;
  return rest > 0 ? -1 : rest < 0 ? 1 : 0;
}

template <class T>
int sign_of(const T& a, const T& b) {
  return a < b ? -1 : b < a ? 1 : 0;
}

// Two numbers or two strings have an order. Nothing else has one.
std::optional<int> order_of(const Value& a, const Value& b) {
  if (const auto* x = std::get_if<std::string>(&a.data)) {
    if (const auto* y = std::get_if<std::string>(&b.data)) return sign_of(*x, *y);
    return std::nullopt;
  }
  const auto* a_int = std::get_if<int64_t>(&a.data);
  const auto* b_int = std::get_if<int64_t>(&b.data);
  const auto* a_float = std::get_if<double>(&a.data);
  const auto* b_float = std::get_if<double>(&b.data);
  if (a_int != nullptr && b_int != nullptr) return sign_of(*a_int, *b_int);
  if (a_float != nullptr && b_float != nullptr) return sign_of(*a_float, *b_float);
  if (a_int != nullptr && b_float != nullptr) return compare_exact(*a_int, *b_float);
  if (a_float != nullptr && b_int != nullptr) return -compare_exact(*b_int, *a_float);
  return std::nullopt;
}

struct TextStatistics {
  double rows = 0;
  double words = 0;
};

// The BM25 score of every row that holds a query word, over the given text fields.
std::vector<Candidate> score_texts(const ModelCollection& collection, const std::vector<const Row*>& allowed,
                                   const std::set<std::string>& query, const std::set<std::string>& fields) {
  std::map<std::string, Candidate> found;
  for (const std::string& field : fields) {
    TextStatistics all;
    std::map<std::string, double> rows_with_word;
    std::map<std::string, std::vector<std::string>> words;  // of each row
    for (const auto& [id, row] : collection.rows) {
      const auto text = row->texts.find(field);
      if (text == row->texts.end()) continue;
      words[id] = words_in(text->second);
      all.rows += 1;
      all.words += static_cast<double>(words[id].size());
      for (const std::string& word : std::set<std::string>(words[id].begin(), words[id].end())) rows_with_word[word] += 1;
    }
    for (const Row* row : allowed) {
      const auto own = words.find(row->id);
      if (own == words.end()) continue;
      const auto length = static_cast<double>(own->second.size());
      for (const std::string& word : query) {
        const auto count = static_cast<double>(std::count(own->second.begin(), own->second.end(), word));
        if (count == 0) continue;
        const double with = rows_with_word[word];
        const double rare = std::log(1 + (all.rows - with + 0.5) / (with + 0.5));
        const double long_text = 1 - 0.75 + 0.75 * length * all.rows / all.words;
        Candidate& candidate = found[row->id];
        candidate.score += rare * count * (1.2 + 1) / (count + 1.2 * long_text);
        candidate.twin += field + "/" + word + "/" + std::to_string(count) + "/" + std::to_string(length) + ";";
      }
    }
  }
  std::vector<Candidate> result;
  for (auto& [id, candidate] : found) {
    candidate.id = id;
    candidate.slack = 1e-5 * std::max(1.0, candidate.score);
    result.push_back(candidate);
  }
  return result;
}

double length_of(const std::vector<float>& vector) {
  double squares = 0;
  for (const float number : vector) squares += static_cast<double>(number) * static_cast<double>(number);
  return std::sqrt(squares);
}

Candidate score_vector(const std::string& id, const std::vector<float>& row, const std::vector<float>& query,
                       index::Metric metric) {
  double product = 0;
  double distance = 0;
  for (size_t i = 0; i < row.size(); ++i) {
    const auto a = static_cast<double>(row[i]);
    const auto b = static_cast<double>(query[i]);
    product += a * b;
    distance += (a - b) * (a - b);
  }
  const double a = length_of(row);
  const double b = length_of(query);
  Candidate candidate{id, 0, 0, std::string(row.size() * sizeof(float), '\0')};
  std::memcpy(candidate.twin.data(), row.data(), candidate.twin.size());
  switch (metric) {
    case index::Metric::kCosine:
      candidate.score = product / (a * b);
      candidate.slack = 1e-5;
      break;
    case index::Metric::kDot:
      candidate.score = product;
      candidate.slack = 1e-5 * a * b + 1e-30;
      break;
    case index::Metric::kL2:
      candidate.score = -std::sqrt(distance);
      candidate.slack = 1e-5 * (a + b) + 1e-30;
      break;
  }
  return candidate;
}

void best_first(std::vector<Candidate>& rows) {
  std::sort(rows.begin(), rows.end(), [](const Candidate& a, const Candidate& b) {
    return a.score != b.score ? a.score > b.score : a.id < b.id;
  });
}

}  // namespace

bool same_value(const Value& a, const Value& b) {
  if (const auto* x = std::get_if<List>(&a.data)) {
    const auto* y = std::get_if<List>(&b.data);
    return y != nullptr && std::equal(x->begin(), x->end(), y->begin(), y->end(), same_value);
  }
  if (const auto* x = std::get_if<Object>(&a.data)) {
    const auto* y = std::get_if<Object>(&b.data);
    return y != nullptr && std::equal(x->begin(), x->end(), y->begin(), y->end(), [](const auto& p, const auto& q) {
             return p.first == q.first && same_value(p.second, q.second);
           });
  }
  if (const auto* x = std::get_if<bool>(&a.data)) {
    const auto* y = std::get_if<bool>(&b.data);
    return y != nullptr && *x == *y;
  }
  if (std::holds_alternative<std::nullptr_t>(a.data)) return std::holds_alternative<std::nullptr_t>(b.data);
  return order_of(a, b) == 0;
}

bool passes(const Filter& filter, const Object& metadata) {
  const auto stored = metadata.find(filter.field);
  const Value* value = stored == metadata.end() ? nullptr : &stored->second;
  const auto child_passes = [&](const Filter& child) { return passes(child, metadata); };
  const auto is_one_of = [&](const Value& item) {
    return std::any_of(filter.values.begin(), filter.values.end(), [&](const Value& v) { return same_value(v, item); });
  };
  const auto ordered = [&](auto rule) {
    if (value == nullptr) return false;
    const std::optional<int> order = order_of(*value, filter.values.at(0));
    return order.has_value() && rule(*order);
  };
  switch (filter.op) {
    case Op::kAnd: return std::all_of(filter.children.begin(), filter.children.end(), child_passes);
    case Op::kOr: return std::any_of(filter.children.begin(), filter.children.end(), child_passes);
    case Op::kNot: return !child_passes(filter.children.at(0));
    case Op::kEq:
    case Op::kIn: return value != nullptr && is_one_of(*value);
    case Op::kNe: return value == nullptr || !is_one_of(*value);
    case Op::kExists: return value != nullptr && !std::holds_alternative<std::nullptr_t>(value->data);
    case Op::kLt: return ordered([](int order) { return order < 0; });
    case Op::kLte: return ordered([](int order) { return order <= 0; });
    case Op::kGt: return ordered([](int order) { return order > 0; });
    case Op::kGte: return ordered([](int order) { return order >= 0; });
    case Op::kContains: {
      const auto* list = value == nullptr ? nullptr : std::get_if<List>(&value->data);
      return list != nullptr && std::any_of(list->begin(), list->end(), is_one_of);
    }
  }
  return false;
}

std::vector<float> stored_vector(const std::vector<float>& vector, index::Metric metric) {
  if (metric != index::Metric::kCosine) return vector;
  const double length = length_of(vector);
  std::vector<float> unit;
  for (const float number : vector) unit.push_back(static_cast<float>(static_cast<double>(number) / length));
  return unit;
}

ListAnswer Model::list(const std::string& name, const ListRequest& request) const {
  ListAnswer answer;
  const ModelCollection* collection = find(name);
  if (collection == nullptr) {
    answer.errors.insert(Code::kNotFound);
    check_list({}, {request.filter, "", request.limit, "", {}}, answer.errors);
    return answer;
  }
  check_list(collection->spec, request, answer.errors);
  if (!answer.errors.empty()) return answer;
  for (const auto& [id, row] : collection->rows) {
    if (request.filter && !passes(*request.filter, row->metadata)) continue;
    if (!request.missing_vector.empty() && row->vectors.contains(request.missing_vector)) continue;
    ++answer.total;
    if (!request.after.empty() && id <= request.after) continue;
    if (answer.rows.size() < request.limit) {
      answer.rows.push_back(row);
    } else {
      answer.next = answer.rows.back()->id;
    }
  }
  return answer;
}

SearchAnswer Model::search(const std::string& name, const SearchRequest& request) const {
  SearchAnswer answer;
  const ModelCollection* collection = find(name);
  if (collection == nullptr) {
    answer.errors.insert(Code::kNotFound);
    if (request.filter) check_filter(*request.filter, answer.errors);
    if (request.k == 0) answer.errors.insert(Code::kInvalidArgument);
    if (request.k > kMaxK) answer.errors.insert(Code::kTooLarge);
    if (request.effort < 10 || request.effort > 4096) answer.errors.insert(Code::kInvalidArgument);
    if (request.text && words_in(*request.text).empty()) answer.errors.insert(Code::kInvalidArgument);
    if (!request.text && !request.vector) answer.errors.insert(Code::kInvalidArgument);
    return answer;
  }
  check_search(collection->spec, request, answer.errors);
  if (!answer.errors.empty()) return answer;

  std::vector<const Row*> allowed;
  std::set<std::string> unknown;
  if (request.filter) add_field_names(*request.filter, unknown);
  for (const IndexedFieldSpec& field : collection->spec.fields) unknown.erase(field.name);
  for (const auto& [id, row] : collection->rows) {
    for (const auto& [key, value] : row->metadata) unknown.erase(key);
    if (!request.filter || passes(*request.filter, row->metadata)) allowed.push_back(row.get());
  }
  answer.unknown_fields.assign(unknown.begin(), unknown.end());

  std::set<std::string> either;
  if (request.vector) {
    const std::string& field = request.vector_field.empty() ? collection->spec.default_vector : request.vector_field;
    const index::Metric metric = find_vector(collection->spec, field)->metric;
    answer.by_vector.emplace();
    for (const Row* row : allowed) {
      const auto vector = row->vectors.find(field);
      if (vector == row->vectors.end()) {
        ++answer.rows_without_vector;
        continue;
      }
      answer.by_vector->push_back(score_vector(row->id, vector->second, *request.vector, metric));
      either.insert(row->id);
    }
    best_first(*answer.by_vector);
  }
  if (request.text) {
    const std::vector<std::string> words = words_in(*request.text);
    const std::vector<std::string>& fields = request.text_fields.empty() ? collection->spec.texts : request.text_fields;
    answer.by_text = score_texts(*collection, allowed, {words.begin(), words.end()}, {fields.begin(), fields.end()});
    for (const Candidate& candidate : *answer.by_text) either.insert(candidate.id);
    best_first(*answer.by_text);
  }
  answer.matches = either.size();
  answer.expected = std::min<uint64_t>(request.k, answer.matches);
  return answer;
}

}  // namespace vw::model
