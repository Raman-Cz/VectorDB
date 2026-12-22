// The calls of the toy engine that read and change rows.
#include <algorithm>

#include "model/toy_engine.h"

namespace vw {

using toy::Collection;
using toy::State;

namespace {

Status first_of(const model::Codes& codes) {
  if (codes.empty()) return {};
  const bool confused = *codes.begin() == Code::kNotFound && VW_PLANT("model.unknown_field_is_invalid");
  return {confused ? Code::kInvalidArgument : *codes.begin(), "the request breaks a rule"};
}

}  // namespace

Status Database::Impl::accepts(const model::Codes& codes) const {
  if (VW_PLANT("model.read_only_before_the_check")) VW_TRY(writable());
  VW_TRY(first_of(codes));
  return writable();
}

Result<uint64_t> Database::create_collection(const CollectionSpec& spec) {
  VW_TRY(impl_->usable());
  model::Codes codes;
  model::check_spec(spec, codes);
  VW_TRY(impl_->accepts(codes));
  State next = impl_->state;
  if (next.collections.contains(spec.name)) return Status(Code::kAlreadyExists, "the name is taken");
  Collection collection{spec, {}};
  if (VW_PLANT("model.dropped_rows_return")) collection.rows = impl_->graves[spec.name];
  if (spec.vectors.size() == 1) collection.spec.default_vector = spec.vectors[0].name;
  next.collections[spec.name] = std::move(collection);
  VW_TRY(impl_->commit(std::move(next), Durability::kDisk, false));
  return impl_->state.seq;
}

Result<uint64_t> Database::drop_collection(const std::string& name) {
  VW_TRY(impl_->writable());
  State next = impl_->state;
  VW_TRY(impl_->find(next, name).status());
  if (VW_PLANT("model.dropped_rows_return")) impl_->graves[name] = next.collections[name].rows;
  next.collections.erase(name);
  VW_TRY(impl_->commit(std::move(next), Durability::kDisk, !VW_PLANT("model.drop_needs_space")));
  return impl_->state.seq;
}

Result<uint64_t> Database::change_schema(const std::string& name, const SchemaChange& change) {
  VW_TRY(impl_->writable());
  State next = impl_->state;
  VW_ASSIGN(Collection* const collection, impl_->find(next, name));
  CollectionSpec& spec = collection->spec;
  model::Codes codes;
  model::check_schema_change(spec, change, codes);
  VW_TRY(first_of(codes));
  for (Row& row : collection->rows) {
    if (change.default_vector && !change.force && !row.vectors.contains(*change.default_vector)) {
      return invalid("rows lack the new default vector");
    }
    if (change.add_field && row.metadata.contains(change.add_field->name) &&
        !model::fits(change.add_field->type, row.metadata.at(change.add_field->name))) {
      return invalid("row " + row.id + " has a value of another type");
    }
    if (change.drop_vector && !VW_PLANT("model.dropped_vectors_return")) row.vectors.erase(*change.drop_vector);
  }
  if (change.add_vector) spec.vectors.push_back(*change.add_vector);
  if (change.drop_vector) std::erase_if(spec.vectors, [&](const auto& field) { return field.name == *change.drop_vector; });
  if (change.default_vector) spec.default_vector = *change.default_vector;
  if (change.add_text) spec.texts.push_back(*change.add_text);
  if (change.add_field) spec.fields.push_back(*change.add_field);
  if (spec.default_vector.empty() && !spec.vectors.empty()) spec.default_vector = spec.vectors[0].name;
  VW_TRY(impl_->commit(std::move(next), Durability::kDisk, false));
  return impl_->state.seq;
}

Result<WriteResult> Database::put(const std::string& name, std::vector<Row> rows, Durability durability) {
  VW_TRY(impl_->usable());
  State next = impl_->state;
  VW_ASSIGN(Collection* const collection, impl_->find(next, name));
  model::Codes codes;
  model::check_rows(collection->spec, rows, codes);
  if (!codes.empty() && VW_PLANT("model.error_changes_rows") && rows.size() > 1) {
    collection->rows.clear();
    impl_->state = std::move(next);
  }
  VW_TRY(impl_->accepts(codes));
  uint64_t inserted = 0;
  uint64_t replaced = 0;
  std::vector<std::string> seen;
  const size_t count = rows.size();
  for (size_t i = 0; i < count; ++i) {
    Row row = std::move(rows[i]);
    for (auto& [field, vector] : row.vectors) {
      for (const VectorFieldSpec& spec : collection->spec.vectors) {
        if (spec.name == field) vector = toy::prepare(vector, spec.metric);
      }
    }
    const bool repeated = std::find(seen.begin(), seen.end(), row.id) != seen.end();
    Row* const old = collection->find(row.id);
    if (!repeated || VW_PLANT("model.counts_repeated_ids")) ++(old == nullptr ? inserted : replaced);
    seen.push_back(row.id);
    if (old == nullptr) {
      collection->rows.push_back(std::move(row));
    } else {
      if (VW_PLANT("model.stale_vector")) row.vectors = old->vectors;
      *old = std::move(row);
    }
    if (count > 1 && i == count / 2 - 1 && VW_PLANT("model.half_a_request")) {
      VW_TRY(impl_->commit(next, durability, false));
    }
  }
  VW_TRY(count > 0 ? impl_->commit(std::move(next), durability, false) : impl_->nothing_changed(durability));
  WriteResult result = impl_->answer(durability);
  result.inserted = inserted;
  result.replaced = replaced;
  return result;
}

Result<WriteResult> Database::set(const std::string& name, std::vector<RowChange> changes, Durability durability) {
  VW_TRY(impl_->usable());
  State next = impl_->state;
  VW_ASSIGN(Collection* const collection, impl_->find(next, name));
  model::Codes codes;
  model::check_changes(collection->spec, changes, codes);
  VW_TRY(impl_->accepts(codes));
  uint64_t changed = 0;
  std::vector<std::string> missing;
  for (size_t i = 0; i < changes.size(); ++i) {
    const RowChange& change = changes[i];
    const bool later = std::any_of(changes.begin() + static_cast<std::ptrdiff_t>(i) + 1, changes.end(),
                                   [&](const RowChange& other) { return other.id == change.id; });
    if (later) continue;
    Row* const row = collection->find(change.id);
    if (row == nullptr) {
      missing.push_back(change.id);
      continue;
    }
    ++changed;
    for (const auto& [field, vector] : change.vectors) {
      row->vectors.erase(field);
      if (!vector) continue;
      for (const VectorFieldSpec& spec : collection->spec.vectors) {
        if (spec.name == field) row->vectors[field] = toy::prepare(*vector, spec.metric);
      }
    }
    for (const auto& [field, text] : change.texts) {
      if (text) row->texts[field] = *text;
      if (!text && !VW_PLANT("model.set_keeps_removed_text")) row->texts.erase(field);
    }
    for (const auto& [field, value] : change.metadata) {
      if (value) row->metadata[field] = *value;
      if (!value) row->metadata.erase(field);
    }
  }
  VW_TRY(changed > 0 ? impl_->commit(std::move(next), durability, false) : impl_->nothing_changed(durability));
  WriteResult result = impl_->answer(durability);
  result.changed = changed;
  result.missing = std::move(missing);
  return result;
}

Result<WriteResult> Database::remove(const std::string& name, const std::vector<std::string>& ids, Durability durability) {
  VW_TRY(impl_->usable());
  State next = impl_->state;
  VW_ASSIGN(Collection* const collection, impl_->find(next, name));
  model::Codes codes;
  for (const std::string& id : ids) model::check_id(id, codes);
  VW_TRY(impl_->accepts(codes));
  const uint64_t deleted = std::erase_if(
      collection->rows, [&](const Row& row) { return std::find(ids.begin(), ids.end(), row.id) != ids.end(); });
  if (deleted > 0 && VW_PLANT("model.delete_not_saved")) {
    ++next.seq;
    impl_->state = std::move(next);
  } else if (deleted > 0 || (!ids.empty() && VW_PLANT("model.no_change_gets_a_seq"))) {
    VW_TRY(impl_->commit(std::move(next), durability, true));
  } else {
    VW_TRY(impl_->nothing_changed(durability));
  }
  WriteResult result = impl_->answer(durability);
  result.deleted = deleted;
  return result;
}

Result<uint64_t> Database::count_where(const std::string& name, const filter::Filter& filter) const {
  VW_TRY(impl_->usable());
  VW_ASSIGN(const Collection* const collection, impl_->find(impl_->state, name));
  model::Codes codes;
  model::check_delete_filter(collection->spec, filter, codes);
  VW_TRY(first_of(codes));
  return static_cast<uint64_t>(std::count_if(collection->rows.begin(), collection->rows.end(), [&](const Row& row) {
    return toy::accepted_by(filter, row.metadata);
  }));
}

Result<WriteResult> Database::remove_where(const std::string& name, const filter::Filter& filter, Durability durability) {
  VW_TRY(count_where(name, filter).status());
  std::vector<std::string> ids;
  for (const Row& row : impl_->state.collections.at(name).rows) {
    if (toy::accepted_by(filter, row.metadata)) ids.push_back(row.id);
  }
  return remove(name, ids, durability);
}

Result<GetResult> Database::get(const std::string& name, const std::vector<std::string>& ids, Include include) const {
  VW_TRY(impl_->usable());
  VW_ASSIGN(Collection* const collection, impl_->find(impl_->state, name));
  model::Codes codes;
  model::check_get(ids, codes);
  VW_TRY(first_of(codes));
  GetResult result;
  result.seq = impl_->state.seq;
  for (const std::string& id : ids) {
    const Row* const row = collection->find(id);
    if (row == nullptr) {
      result.missing.push_back(id);
    } else {
      result.rows.push_back(toy::copy_parts(*row, include));
    }
  }
  return result;
}

Result<ListResult> Database::list(const std::string& name, const ListRequest& request) const {
  VW_TRY(impl_->usable());
  VW_ASSIGN(const Collection* const collection, impl_->find(impl_->state, name));
  model::Codes codes;
  model::check_list(collection->spec, request, codes);
  if (VW_PLANT("model.no_page_limit")) codes.erase(Code::kTooLarge);
  VW_TRY(first_of(codes));
  ListResult result = toy::list(*collection, request);
  result.seq = impl_->state.seq;
  return result;
}

Result<SearchResponse> Database::search(const std::string& name, const SearchRequest& request) const {
  VW_TRY(impl_->usable());
  VW_ASSIGN(const Collection* const collection, impl_->find(impl_->state, name));
  model::Codes codes;
  model::check_search(collection->spec, request, codes);
  VW_TRY(first_of(codes));
  SearchResponse response = toy::search(*collection, request, impl_->env.clock);
  response.seq = impl_->state.seq;
  return response;
}

}  // namespace vw
