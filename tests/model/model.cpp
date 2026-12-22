// The writes of the model. The searches are in model_search.cpp.
#include "model/model.h"

#include <algorithm>

namespace vw::model {
namespace {

// A default is needed as soon as there is a vector field, and one field alone is the default.
void fill_default(CollectionSpec& spec) {
  if (spec.default_vector.empty() && spec.vectors.size() == 1) spec.default_vector = spec.vectors[0].name;
}

template <class T>
void change_part(std::map<std::string, T>& parts, const std::string& name, const std::optional<T>& value) {
  if (value.has_value()) {
    parts[name] = *value;
  } else {
    parts.erase(name);
  }
}

}  // namespace

const ModelCollection* Model::find(const std::string& collection) const {
  const auto it = collections.find(collection);
  return it == collections.end() ? nullptr : &it->second;
}

WriteAnswer Model::create_collection(const CollectionSpec& spec) {
  WriteAnswer answer;
  check_spec(spec, answer.errors);
  if (collections.contains(spec.name)) answer.errors.insert(Code::kAlreadyExists);
  if (!answer.errors.empty()) return answer;
  ModelCollection collection{spec, {}};
  fill_default(collection.spec);
  collections[spec.name] = std::move(collection);
  answer.changed = true;
  return answer;
}

WriteAnswer Model::drop_collection(const std::string& name) {
  WriteAnswer answer;
  if (collections.erase(name) == 0) answer.errors.insert(Code::kNotFound);
  answer.changed = answer.errors.empty();
  return answer;
}

WriteAnswer Model::change_schema(const std::string& name, const SchemaChange& change) {
  WriteAnswer answer;
  const auto it = collections.find(name);
  if (it == collections.end()) {
    answer.errors.insert(Code::kNotFound);
    return answer;
  }
  ModelCollection next = it->second;
  check_schema_change(next.spec, change, answer.errors);
  if (change.default_vector && !change.force) {
    for (const auto& [id, row] : next.rows) {
      if (!row->vectors.contains(*change.default_vector)) answer.errors.insert(Code::kInvalidArgument);
    }
  }
  if (change.add_field) {
    for (const auto& [id, row] : next.rows) {
      const auto value = row->metadata.find(change.add_field->name);
      if (value != row->metadata.end() && !fits(change.add_field->type, value->second)) {
        answer.errors.insert(Code::kInvalidArgument);
      }
    }
  }
  if (!answer.errors.empty()) return answer;

  if (change.add_vector) next.spec.vectors.push_back(*change.add_vector);
  if (change.default_vector) next.spec.default_vector = *change.default_vector;
  if (change.add_text) next.spec.texts.push_back(*change.add_text);
  if (change.add_field) next.spec.fields.push_back(*change.add_field);
  if (change.drop_vector) {
    std::erase_if(next.spec.vectors, [&](const VectorFieldSpec& field) { return field.name == *change.drop_vector; });
    // The values go with the field. A new field with the old name starts empty.
    for (auto& [id, row] : next.rows) {
      Row without = *row;
      if (without.vectors.erase(*change.drop_vector) > 0) row = std::make_shared<const Row>(std::move(without));
    }
  }
  fill_default(next.spec);
  it->second = std::move(next);
  answer.changed = true;
  return answer;
}

WriteAnswer Model::put(const std::string& name, const std::vector<Row>& rows) {
  WriteAnswer answer;
  const auto it = collections.find(name);
  if (it == collections.end()) {
    check_rows({}, rows, answer.errors);
    answer.errors.insert(Code::kNotFound);
    return answer;
  }
  check_rows(it->second.spec, rows, answer.errors);
  if (!answer.errors.empty()) return answer;
  std::map<std::string, const Row*> last;  // the last row with an id wins
  for (const Row& row : rows) last[row.id] = &row;
  for (const auto& [id, row] : last) {
    ++(it->second.rows.contains(id) ? answer.counts.replaced : answer.counts.inserted);
    it->second.rows[id] = std::make_shared<const Row>(*row);
  }
  answer.changed = !last.empty();
  return answer;
}

WriteAnswer Model::set(const std::string& name, const std::vector<RowChange>& changes) {
  WriteAnswer answer;
  const auto it = collections.find(name);
  if (it == collections.end()) {
    check_changes({}, changes, answer.errors);
    answer.errors.insert(Code::kNotFound);
    return answer;
  }
  check_changes(it->second.spec, changes, answer.errors);
  if (!answer.errors.empty()) return answer;
  std::map<std::string, const RowChange*> last;
  for (const RowChange& change : changes) last[change.id] = &change;
  for (const auto& [id, change] : last) {
    const auto old = it->second.rows.find(id);
    if (old == it->second.rows.end()) {
      answer.counts.missing.push_back(id);
      continue;
    }
    Row row = *old->second;
    for (const auto& [part, value] : change->vectors) change_part(row.vectors, part, value);
    for (const auto& [part, value] : change->texts) change_part(row.texts, part, value);
    for (const auto& [part, value] : change->metadata) change_part(row.metadata, part, value);
    old->second = std::make_shared<const Row>(std::move(row));
    ++answer.counts.changed;
  }
  answer.changed = answer.counts.changed > 0;
  return answer;
}

WriteAnswer Model::remove(const std::string& name, const std::vector<std::string>& ids) {
  WriteAnswer answer;
  const auto it = collections.find(name);
  if (it == collections.end()) {
    answer.errors.insert(Code::kNotFound);
  }
  for (const std::string& id : ids) check_id(id, answer.errors);
  if (ids.size() > kRowsPerRequest) answer.errors.insert(Code::kTooLarge);
  if (!answer.errors.empty()) return answer;
  for (const std::string& id : ids) answer.counts.deleted += it->second.rows.erase(id);
  answer.changed = answer.counts.deleted > 0;
  return answer;
}

WriteAnswer Model::remove_where(const std::string& name, const filter::Filter& filter) {
  WriteAnswer answer;
  const auto it = collections.find(name);
  if (it == collections.end()) {
    answer.errors.insert(Code::kNotFound);
    check_filter(filter, answer.errors);
    return answer;
  }
  check_delete_filter(it->second.spec, filter, answer.errors);
  if (!answer.errors.empty()) return answer;
  answer.counts.deleted =
      std::erase_if(it->second.rows, [&](const auto& item) { return passes(filter, item.second->metadata); });
  answer.changed = answer.counts.deleted > 0;
  return answer;
}

}  // namespace vw::model
