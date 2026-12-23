// What a database must answer and hold, written from docs/API.md. It keeps the rows in maps.
// It does not use code of src/engine, only its types.
#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "engine/types.h"
#include "fuzz_rules.h"

namespace vw::fuzz {

// The error codes that a call may give. A request with several mistakes may answer with any of
// them. Without a mistake, the call must work.
class Mistakes {
 public:
  void add(bool is_mistake, Code code) {
    if (is_mistake) codes_.insert(code);
  }
  void add(const Mistakes& more) { codes_.insert(more.codes_.begin(), more.codes_.end()); }
  bool none() const { return codes_.empty(); }
  bool allow(const Status& status) const { return none() ? status.ok() : codes_.contains(status.code()); }

 private:
  std::set<Code> codes_;
};

struct Collection {
  CollectionSpec spec;
  std::map<std::string, Row> rows;
};

template <class Field>
const Field* named(const std::vector<Field>& fields, const std::string& name) {
  const auto it = std::ranges::find(fields, name, &Field::name);
  return it == fields.end() ? nullptr : &*it;
}
inline bool contains(const std::vector<std::string>& names, const std::string& name) {
  return std::ranges::find(names, name) != names.end();
}

// --- Section 8: limits ---
inline Mistakes name_mistakes(const std::string& name) {
  Mistakes out;
  const auto allowed = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-'; };
  out.add(name.empty() || name.size() > 64 || !std::ranges::all_of(name, allowed), Code::kInvalidArgument);
  out.add(name.size() > 64, Code::kTooLarge);  // section 2 gives the limit, and section 8 does not
  return out;
}
inline bool has_control_character(const std::string& id) {
  for (size_t i = 0; i < id.size(); ++i) {
    const auto byte = static_cast<uint8_t>(id[i]);
    if (byte < 0x20 || byte == 0x7F) return true;
    if (byte == 0xC2 && i + 1 < id.size() && static_cast<uint8_t>(id[i + 1]) < 0xA0) return true;  // U+0080 to U+009F
  }
  return false;
}
inline Mistakes id_mistakes(const std::string& id) {
  Mistakes out;
  out.add(id.size() > 512, Code::kTooLarge);
  out.add(id.empty() || !valid_utf8(id) || has_control_character(id), Code::kInvalidArgument);
  return out;
}
inline Mistakes metadata_mistakes(const std::vector<IndexedFieldSpec>& declared, const filter::Object& metadata) {
  Mistakes out;
  if (!rules::allowed(metadata, 1)) {  // a limit or a rule
    out.add(true, Code::kInvalidArgument);
    out.add(true, Code::kTooLarge);
  }
  for (const IndexedFieldSpec& field : declared) {
    const auto value = metadata.find(field.name);
    if (value != metadata.end()) out.add(!rules::fits(field.type, value->second), Code::kInvalidArgument);
  }
  return out;
}
inline Mistakes filter_mistakes(const filter::Filter& filter) {
  Mistakes out;
  out.add(!rules::allowed(filter), Code::kInvalidArgument);
  out.add(!rules::allowed(filter), Code::kTooLarge);
  return out;
}

// --- Vectors ---
inline double length_of(const std::vector<float>& vector) {
  double squares = 0;
  for (const float number : vector) squares += static_cast<double>(number) * static_cast<double>(number);
  return std::sqrt(squares);
}
inline Mistakes vector_mistakes(const VectorFieldSpec& field, const std::vector<float>& vector) {
  Mistakes out;
  const double length = length_of(vector);  // also NaN and infinity show here
  const bool wrong_length = !std::isfinite(length) || (field.metric == index::Metric::kCosine ? length == 0 : length > 1e18);
  out.add(vector.size() != field.dim || wrong_length, Code::kInvalidArgument);
  out.add(vector.size() > 8192, Code::kTooLarge);
  return out;
}
// What get() returns for it: the unit vector for cosine.
inline std::vector<float> stored_vector(const VectorFieldSpec& field, std::vector<float> vector) {
  if (field.metric != index::Metric::kCosine) return vector;
  const double length = length_of(vector);
  for (float& number : vector) number = static_cast<float>(static_cast<double>(number) / length);
  return vector;
}
inline double score_of(index::Metric metric, const std::vector<float>& a, const std::vector<float>& b) {
  double product = 0;
  double squares = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const double x = a[i];
    const double y = b[i];
    product += x * y;
    squares += (x - y) * (x - y);
  }
  return metric == index::Metric::kL2 ? -std::sqrt(squares) : product;
}
// How far a score of 32-bit floats may be from the exact one.
inline double score_error(index::Metric metric, const std::vector<float>& a, const std::vector<float>& b) {
  const double size = metric == index::Metric::kL2 ? length_of(a) + length_of(b) : length_of(a) * length_of(b);
  return 1e-5 * size + 1e-30;
}

// --- Rows ---
inline bool same_vectors(const std::map<std::string, std::vector<float>>& a, const std::map<std::string, std::vector<float>>& b) {
  return std::ranges::equal(a, b, [](const auto& one, const auto& two) {
    return one.first == two.first && std::ranges::equal(one.second, two.second, [](float x, float y) {
      return x == y || std::abs(static_cast<double>(x) - static_cast<double>(y)) < 1e-6;  // two ways to round a unit vector
    });
  });
}

// The model of all collections.
struct Model {
  std::map<std::string, Collection> collections;

  Collection* find(const std::string& name) {
    const auto it = collections.find(name);
    return it == collections.end() ? nullptr : &it->second;
  }

  Mistakes check_create(const CollectionSpec& spec) const;
  Mistakes check_change(const Collection& collection, const SchemaChange& change) const;
  static void change(Collection& collection, const SchemaChange& change);
};

inline Mistakes check_new_vector(const VectorFieldSpec& field) {
  Mistakes out = name_mistakes(field.name);
  const auto metric = static_cast<uint8_t>(field.metric);
  out.add(field.dim == 0 || metric < 1 || metric > 3 || !valid_utf8(field.model), Code::kInvalidArgument);
  out.add(field.dim > 8192 || field.model.size() > 512, Code::kTooLarge);
  return out;
}
inline Mistakes check_new_field(const IndexedFieldSpec& field) {
  Mistakes out = name_mistakes(field.name);
  const auto type = static_cast<uint8_t>(field.type);
  out.add(type < 1 || type > 4, Code::kInvalidArgument);
  return out;
}
template <class Names>
bool has_repeated(Names names) {
  std::ranges::sort(names);
  return std::ranges::adjacent_find(names) != names.end();
}

inline Mistakes Model::check_create(const CollectionSpec& spec) const {
  Mistakes out = name_mistakes(spec.name);
  out.add(collections.contains(spec.name), Code::kAlreadyExists);
  out.add(spec.vectors.size() > 16, Code::kTooLarge);
  std::vector<std::string> vectors;
  std::vector<std::string> fields;
  for (const VectorFieldSpec& field : spec.vectors) {
    out.add(check_new_vector(field));
    vectors.push_back(field.name);
  }
  for (const std::string& name : spec.texts) out.add(name_mistakes(name));
  for (const IndexedFieldSpec& field : spec.fields) {
    out.add(check_new_field(field));
    fields.push_back(field.name);
  }
  out.add(has_repeated(vectors) || has_repeated(spec.texts) || has_repeated(fields), Code::kInvalidArgument);
  const bool unknown_default = !spec.default_vector.empty() && !contains(vectors, spec.default_vector);
  out.add(unknown_default || (spec.default_vector.empty() && vectors.size() > 1), Code::kInvalidArgument);
  out.add(unknown_default, Code::kNotFound);
  return out;
}

inline Mistakes Model::check_change(const Collection& collection, const SchemaChange& change) const {
  const CollectionSpec& spec = collection.spec;
  Mistakes out;
  const int actions = int{change.add_vector.has_value()} + int{change.drop_vector.has_value()} + int{change.default_vector.has_value()} +
                      int{change.add_text.has_value()} + int{change.add_field.has_value()};
  out.add(actions != 1 || (change.force && !change.default_vector), Code::kInvalidArgument);
  if (change.add_vector) {
    out.add(check_new_vector(*change.add_vector));
    out.add(named(spec.vectors, change.add_vector->name) != nullptr, Code::kAlreadyExists);
    out.add(spec.vectors.size() >= 16, Code::kTooLarge);
  }
  if (change.drop_vector) {
    out.add(named(spec.vectors, *change.drop_vector) == nullptr, Code::kNotFound);
    out.add(*change.drop_vector == spec.default_vector, Code::kInvalidArgument);
  }
  if (change.default_vector) {
    const std::string& name = *change.default_vector;
    const bool is_complete = std::ranges::all_of(collection.rows, [&](const auto& row) { return row.second.vectors.contains(name); });
    out.add(named(spec.vectors, name) == nullptr, Code::kNotFound);
    out.add(!is_complete && !change.force, Code::kInvalidArgument);
  }
  if (change.add_text) {
    out.add(name_mistakes(*change.add_text));
    out.add(contains(spec.texts, *change.add_text), Code::kAlreadyExists);
  }
  if (change.add_field) {
    out.add(check_new_field(*change.add_field));
    out.add(named(spec.fields, change.add_field->name) != nullptr, Code::kAlreadyExists);
    for (const auto& [id, row] : collection.rows) {
      const auto value = row.metadata.find(change.add_field->name);
      if (value != row.metadata.end()) out.add(!rules::fits(change.add_field->type, value->second), Code::kInvalidArgument);
    }
  }
  return out;
}

// The change has no mistake.
inline void Model::change(Collection& collection, const SchemaChange& change) {
  CollectionSpec& spec = collection.spec;
  if (change.add_vector) {
    spec.vectors.push_back(*change.add_vector);
    if (spec.vectors.size() == 1) spec.default_vector = change.add_vector->name;
  }
  if (change.drop_vector) {
    std::erase_if(spec.vectors, [&](const VectorFieldSpec& field) { return field.name == *change.drop_vector; });
    for (auto& [id, row] : collection.rows) row.vectors.erase(*change.drop_vector);
  }
  if (change.default_vector) spec.default_vector = *change.default_vector;
  if (change.add_text) spec.texts.push_back(*change.add_text);
  if (change.add_field) spec.fields.push_back(*change.add_field);
}

}  // namespace vw::fuzz
