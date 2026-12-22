// A slow and plain reference for every read: a list of row versions, and the rules of docs/API.md
// sections 4 to 6 written a second time. It uses no code of the engine, the index, the filters or
// the text module for its answers.
//
// The vectors in these tests give exact scores: small whole numbers, and unit vectors whose numbers
// are 0, 1 or a half. So equal scores are really equal, and the order of the ids is tested.
#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>

#include "engine/snapshot.h"
#include "engine_test_rows.h"

namespace vw::test {

struct Version {
  TestRow row;
  uint64_t seq = 0;
  uint64_t deleted = kNeverDeleted;
};

// Lower-case letters and digits. The tests use ASCII texts only.
inline std::vector<std::string> plain_words(const std::string& text) {
  std::vector<std::string> words(1);
  for (const char c : text) {
    if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
      words.back() += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    } else if (!words.back().empty()) {
      words.emplace_back();
    }
  }
  if (words.back().empty()) words.pop_back();
  return words;
}

// --- Filters: the table of API.md section 6. The tests use whole numbers below 2^53 only. ---
inline bool is_number(const filter::Value& v) {
  return std::holds_alternative<int64_t>(v.data) || std::holds_alternative<double>(v.data);
}
inline double number_of(const filter::Value& v) {
  const auto* whole = std::get_if<int64_t>(&v.data);
  return whole != nullptr ? static_cast<double>(*whole) : std::get<double>(v.data);
}
inline bool plain_equal(const filter::Value& a, const filter::Value& b) {
  if (is_number(a) && is_number(b)) return number_of(a) == number_of(b);
  if (a.data.index() != b.data.index()) return false;
  if (const auto* text = std::get_if<std::string>(&a.data)) return *text == std::get<std::string>(b.data);
  if (const auto* flag = std::get_if<bool>(&a.data)) return *flag == std::get<bool>(b.data);
  if (const auto* list = std::get_if<filter::List>(&a.data)) {
    return std::ranges::equal(*list, std::get<filter::List>(b.data), plain_equal);
  }
  return std::holds_alternative<std::nullptr_t>(a.data);  // objects do not occur in these tests
}
inline bool plain_match(const filter::Filter& f, const filter::Object& metadata) {
  using filter::Op;
  const auto child = [&](const filter::Filter& c) { return plain_match(c, metadata); };
  if (f.op == Op::kAnd) return std::ranges::all_of(f.children, child);
  if (f.op == Op::kOr) return std::ranges::any_of(f.children, child);
  if (f.op == Op::kNot) return !child(f.children.at(0));
  const auto entry = metadata.find(f.field);
  if (entry == metadata.end()) return f.op == Op::kNe;
  const filter::Value& v = entry->second;
  const auto same = [&](const filter::Value& wanted) { return plain_equal(v, wanted); };
  switch (f.op) {
    case Op::kEq: return same(f.values.at(0));
    case Op::kNe: return !same(f.values.at(0));
    case Op::kIn: return std::ranges::any_of(f.values, same);
    case Op::kExists: return !std::holds_alternative<std::nullptr_t>(v.data);
    case Op::kContains: {
      const auto* list = std::get_if<filter::List>(&v.data);
      return list != nullptr && std::ranges::any_of(*list, [&](const auto& item) { return plain_equal(item, f.values.at(0)); });
    }
    default: break;
  }
  int order = 0;
  if (is_number(v) && is_number(f.values.at(0))) {
    const double difference = number_of(v) - number_of(f.values[0]);
    order = difference < 0 ? -1 : difference > 0 ? 1 : 0;
  } else if (std::holds_alternative<std::string>(v.data) && std::holds_alternative<std::string>(f.values[0].data)) {
    order = std::get<std::string>(v.data).compare(std::get<std::string>(f.values[0].data));
  } else {
    return false;
  }
  return f.op == Op::kLt ? order < 0 : f.op == Op::kLte ? order <= 0 : f.op == Op::kGt ? order > 0 : order >= 0;
}

inline void collect_names(const filter::Filter& f, std::set<std::string>& names) {
  if (f.children.empty()) names.insert(f.field);
  for (const filter::Filter& child : f.children) collect_names(child, names);
}

// --- Scores ---
inline float plain_score(const std::vector<float>& a, const std::vector<float>& b, Metric metric) {
  double sum = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const double x = static_cast<double>(a[i]);
    const double y = static_cast<double>(b[i]);
    sum += metric == Metric::kL2 ? (x - y) * (x - y) : x * y;
  }
  return static_cast<float>(metric == Metric::kL2 ? 0.0 - std::sqrt(sum) : sum);
}

struct Ranked {
  std::string id;
  float score = 0;
};
inline void sort_ranked(std::vector<Ranked>& rows) {
  std::sort(rows.begin(), rows.end(), [](const Ranked& a, const Ranked& b) {
    return a.score != b.score ? a.score > b.score : a.id < b.id;
  });
}

// Everything that was ever stored in one collection.
class Reference {
 public:
  std::vector<Version> versions;

  std::vector<const Version*> visible(uint64_t seq) const {
    std::vector<const Version*> out;
    for (const Version& v : versions) {
      if (v.seq <= seq && seq < v.deleted) out.push_back(&v);
    }
    return out;
  }
  const Version* find(const std::string& id, uint64_t seq) const {
    for (const Version* v : visible(seq)) {
      if (v->row.id == id) return v;
    }
    return nullptr;
  }
  std::vector<const Version*> matching(uint64_t seq, const std::optional<filter::Filter>& filter) const {
    std::vector<const Version*> out = visible(seq);
    if (filter) std::erase_if(out, [&](const Version* v) { return !plain_match(*filter, v->row.metadata); });
    return out;
  }

  // BM25 over one field for the rows that match, with statistics over all visible rows.
  std::map<std::string, double> text_scores(uint32_t field, uint64_t seq, const std::string& query,
                                            const std::vector<const Version*>& matches) const {
    std::vector<const Version*> with_text = visible(seq);
    std::erase_if(with_text, [&](const Version* v) { return !v->row.texts.contains(field); });
    double all_words = 0;
    for (const Version* v : with_text) all_words += static_cast<double>(plain_words(v->row.texts.at(field)).size());
    const auto n = static_cast<double>(with_text.size());
    std::map<std::string, double> scores;
    const std::vector<std::string> words = plain_words(query);
    for (const std::string& word : std::set<std::string>(words.begin(), words.end())) {
      const auto count_in = [&](const Version* v) {
        return static_cast<double>(std::ranges::count(plain_words(v->row.texts.at(field)), word));
      };
      const auto holding = static_cast<double>(std::ranges::count_if(with_text, [&](auto* v) { return count_in(v) > 0; }));
      const double idf = std::log(1 + (n - holding + 0.5) / (holding + 0.5));
      for (const Version* v : matches) {
        if (!v->row.texts.contains(field) || count_in(v) == 0) continue;
        const double length = static_cast<double>(plain_words(v->row.texts.at(field)).size());
        scores[v->row.id] += idf * count_in(v) * 2.2 / (count_in(v) + 1.2 * (1 - 0.75 + 0.75 * length / (all_words / n)));
      }
    }
    return scores;
  }

  // The complete answer of a search that never uses a graph.
  SearchResponse search(const store::Schema& schema, uint64_t seq, const SearchRequest& request) const;
  ListResult list(const store::Schema& schema, uint64_t seq, const ListRequest& request) const;
};

inline uint32_t field_id(const auto& fields, const std::string& name) {
  for (const auto& field : fields) {
    if (field.name == name) return field.id;
  }
  return 0;
}

inline Row plain_row(const store::Schema& schema, const Version& version, Include include) {
  Row out;
  out.id = version.row.id;
  for (const auto& field : schema.vectors) {
    if (include.vectors && version.row.vectors.contains(field.id)) out.vectors[field.name] = version.row.vectors.at(field.id);
  }
  for (const auto& field : schema.texts) {
    if (include.texts && version.row.texts.contains(field.id)) out.texts[field.name] = version.row.texts.at(field.id);
  }
  if (include.metadata) out.metadata = version.row.metadata;
  return out;
}

inline SearchResponse Reference::search(const store::Schema& schema, uint64_t seq, const SearchRequest& request) const {
  SearchResponse out;
  out.seq = seq;
  const std::vector<const Version*> matches = matching(seq, request.filter);
  std::set<std::string> possible;
  std::vector<Ranked> by_vector;
  std::vector<Ranked> by_text;
  if (request.vector) {
    const uint32_t id = request.vector_field.empty() ? schema.default_vector : field_id(schema.vectors, request.vector_field);
    const auto field = *std::ranges::find(schema.vectors, id, &store::VectorField::id);
    for (const Version* v : matches) {
      if (!v->row.vectors.contains(id)) {
        ++out.rows_without_vector;
        continue;
      }
      possible.insert(v->row.id);
      by_vector.push_back({v->row.id, plain_score(*request.vector, v->row.vectors.at(id), metric_of(field))});
    }
    sort_ranked(by_vector);
  }
  if (request.text) {
    std::map<std::string, double> sums;
    for (const auto& field : schema.texts) {
      const bool wanted = request.text_fields.empty() || std::ranges::count(request.text_fields, field.name) > 0;
      if (!wanted) continue;
      for (const auto& [id, score] : text_scores(field.id, seq, *request.text, matches)) sums[id] += score;
    }
    for (const auto& [id, score] : sums) {
      possible.insert(id);
      by_text.push_back({id, static_cast<float>(score)});
    }
    sort_ranked(by_text);
  }
  out.expected = std::min<uint64_t>(request.k, possible.size());

  std::map<std::string, SearchHit> hits;
  std::vector<Ranked> order = request.vector ? by_vector : by_text;
  const size_t side = std::max(100U, 4 * request.k);
  std::map<std::string, double> fused;
  for (size_t i = 0; i < by_vector.size() && (!request.text || i < side); ++i) {
    hits[by_vector[i].id].vector_score = by_vector[i].score;
    fused[by_vector[i].id] += 1.0 / static_cast<double>(60 + i + 1);
  }
  for (size_t i = 0; i < by_text.size() && (!request.vector || i < side); ++i) {
    hits[by_text[i].id].text_score = by_text[i].score;
    fused[by_text[i].id] += 1.0 / static_cast<double>(60 + i + 1);
  }
  if (request.vector && request.text) {
    order.clear();
    for (const auto& [id, score] : fused) order.push_back({id, static_cast<float>(score)});
    sort_ranked(order);
  }
  for (size_t i = 0; i < std::min<size_t>(request.k, order.size()); ++i) {
    SearchHit hit = hits[order[i].id];
    hit.score = order[i].score;
    hit.row = plain_row(schema, *find(order[i].id, seq), request.include);
    out.hits.push_back(hit);
  }
  if (request.filter) {
    std::set<std::string> names;
    collect_names(*request.filter, names);
    for (const std::string& name : names) {
      const auto has = [&](const Version* v) { return v->row.metadata.contains(name); };
      if (field_id(schema.fields, name) == 0 && std::ranges::none_of(visible(seq), has)) out.unknown_fields.push_back(name);
    }
  }
  return out;
}

inline ListResult Reference::list(const store::Schema& schema, uint64_t seq, const ListRequest& request) const {
  ListResult out;
  out.seq = seq;
  const uint32_t missing = field_id(schema.vectors, request.missing_vector);
  std::map<std::string, const Version*> by_id;
  for (const Version* v : matching(seq, request.filter)) {
    if (!request.missing_vector.empty() && v->row.vectors.contains(missing)) continue;
    ++out.total;
    if (v->row.id > request.after) by_id[v->row.id] = v;
  }
  for (const auto& [id, v] : by_id) {
    if (out.rows.size() == request.limit) {
      out.next = out.rows.back().id;
      break;
    }
    out.rows.push_back(plain_row(schema, *v, request.include));
  }
  return out;
}

// --- Comparing. Each function names the first difference; an empty text means equal. ---
inline bool near(float a, float b) { return a == b || std::abs(a - b) <= 1e-5F * std::max(std::abs(a), std::abs(b)); }
inline bool near(const std::optional<float>& a, const std::optional<float>& b) {
  return a.has_value() == b.has_value() && (!a || near(*a, *b));
}
inline std::string difference(const Row& a, const Row& b) {
  if (a.id != b.id) return "id " + a.id + " and " + b.id;
  if (a.vectors != b.vectors) return "vectors of " + a.id;
  if (a.texts != b.texts) return "texts of " + a.id;
  ByteWriter bytes_a;
  ByteWriter bytes_b;
  filter::write_object(bytes_a, a.metadata);
  filter::write_object(bytes_b, b.metadata);
  if (!std::ranges::equal(bytes_a.span(), bytes_b.span())) return "metadata of " + a.id;
  return "";
}
inline std::string difference(const SearchResponse& a, const SearchResponse& b) {
  if (a.hits.size() != b.hits.size()) return "hits " + std::to_string(a.hits.size()) + " and " + std::to_string(b.hits.size());
  for (size_t i = 0; i < a.hits.size(); ++i) {
    const std::string where = "hit " + std::to_string(i) + ": ";
    if (const std::string row = difference(a.hits[i].row, b.hits[i].row); !row.empty()) return where + row;
    if (!near(a.hits[i].score, b.hits[i].score)) return where + "score";
    if (!near(a.hits[i].vector_score, b.hits[i].vector_score)) return where + "vector_score";
    if (!near(a.hits[i].text_score, b.hits[i].text_score)) return where + "text_score";
  }
  if (a.expected != b.expected) return "expected " + std::to_string(a.expected) + " and " + std::to_string(b.expected);
  if (a.exact != b.exact || a.method != b.method || a.stopped_early != b.stopped_early) return "exact, method or stopped_early";
  if (a.rows_without_vector != b.rows_without_vector) return "rows_without_vector";
  if (a.unknown_fields != b.unknown_fields) return "unknown_fields";
  if (a.seq != b.seq) return "seq";
  return "";
}
inline std::string difference(const ListResult& a, const ListResult& b) {
  if (a.rows.size() != b.rows.size()) return "rows " + std::to_string(a.rows.size()) + " and " + std::to_string(b.rows.size());
  for (size_t i = 0; i < a.rows.size(); ++i) {
    if (const std::string row = difference(a.rows[i], b.rows[i]); !row.empty()) return row;
  }
  if (a.next != b.next) return "next";
  if (a.total != b.total) return "total " + std::to_string(a.total) + " and " + std::to_string(b.total);
  return a.seq != b.seq ? "seq" : "";
}

}  // namespace vw::test
