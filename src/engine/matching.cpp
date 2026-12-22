#include "engine/matching.h"

#include "base/plant.h"

namespace vw {
namespace {

constexpr uint32_t kRowsPerQuestion = 1024;  // rows between two calls of should_stop

// Reads row by row, because the first row with the field ends the search. For a real field that is
// almost always one of the first rows. Nothing after a stop.
std::optional<bool> field_is_unknown(const CollectionView& view, const Matching& rows, const std::string& field,
                                     const std::function<bool()>& should_stop) {
  filter::Filter has_field;
  has_field.op = filter::Op::kOr;
  has_field.children.resize(2);
  has_field.children[0].op = filter::Op::kExists;
  has_field.children[0].field = field;
  has_field.children[1].op = filter::Op::kEq;
  has_field.children[1].field = field;
  has_field.children[1].values = {filter::Value{nullptr}};
  if (VW_PLANT("engine.null_field_is_unknown")) has_field.children.pop_back();
  uint32_t looked_at = 0;
  for (size_t i = 0; i < view.sources.size(); ++i) {
    const std::vector<uint64_t>& words = rows.sources[i].visible.words();
    for (size_t w = 0; w < words.size(); ++w) {
      for (uint64_t bits = words[w]; bits != 0; bits &= bits - 1) {
        if (should_stop && looked_at++ % kRowsPerQuestion == 0 && should_stop()) return std::nullopt;
        const auto row = static_cast<uint32_t>(w * 64) + static_cast<uint32_t>(std::countr_zero(bits));
        if (filter::matches_stored(has_field, view.sources[i]->metadata(row))) return false;
      }
    }
  }
  return true;
}

}  // namespace

Result<Matching> match_rows(const CollectionView& view, uint64_t seq, const std::optional<filter::Filter>& filter,
                            const std::function<bool()>& should_stop) {
  if (filter) VW_TRY(filter::check_filter(*filter));
  const std::function<bool()> stop_asked = [&] { return should_stop && should_stop(); };
  Matching out;
  for (const auto& source : view.sources) {
    SourceRows& of_source = out.sources.emplace_back();
    of_source.rows = source->row_count();
    of_source.visible = source->visible_rows(seq, of_source.rows);
    if (!filter) {
      of_source.matching = of_source.visible;
      continue;
    }
    of_source.matching = Bitmap(of_source.rows);
    if (out.stopped) continue;
    std::map<std::string, const filter::FieldIndex*> indexes;
    for (const store::IndexedField& field : view.schema->fields) {
      const filter::FieldIndex* index = source->field_index(field.id);
      if (index != nullptr) indexes.emplace(field.name, index);
    }
    const auto metadata = [&](uint32_t row) { return source->metadata(row); };
    VW_ASSIGN(filter::FoundRows found, filter::find_rows(*filter, of_source.rows, indexes, metadata, stop_asked));
    of_source.matching = std::move(found.rows);
    if (!VW_PLANT("engine.filter_shows_deleted_rows")) of_source.matching &= of_source.visible;
    out.stopped = found.stopped;
  }
  return out;
}

UnknownFields unknown_fields(const CollectionView& view, const Matching& rows, const filter::Filter& filter,
                             const std::function<bool()>& should_stop) {
  UnknownFields out;
  for (const std::string& field : filter::fields_of(filter)) {
    if (field_named(view.schema->fields, field) != nullptr) continue;
    const std::optional<bool> unknown = field_is_unknown(view, rows, field, should_stop);
    if (unknown == true) out.names.push_back(field);
    if (!unknown) out.stopped = true;
  }
  return out;
}

Result<const store::VectorField*> vector_field_named(const store::Schema& schema, const std::string& name) {
  const store::VectorField* field = field_named(schema.vectors, name);
  if (field == nullptr) return Status(Code::kNotFound, "there is no vector field " + name);
  return field;
}

}  // namespace vw
