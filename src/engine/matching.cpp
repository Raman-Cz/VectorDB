#include "engine/matching.h"

#include <bit>
#include <set>
#include <string_view>

#include "base/plant.h"
#include "filter/stop_check.h"
#include "filter/stored_value.h"

namespace vw {
namespace {

constexpr uint64_t kStepsPerRow = 64;  // for a StopCheck

// Takes the names that this row has out of `names`. A null counts as "has".
void remove_names_of(ByteSpan metadata, std::set<std::string_view>& names, bool skip_null) {
  ByteReader in(metadata);
  while (in.ok() && !in.at_end()) {
    const std::string_view name = filter::read_key(in);
    const filter::StoredValue value = filter::read_value(in);
    if (skip_null && std::holds_alternative<std::nullptr_t>(value.data)) continue;
    names.erase(name);
  }
}

// The same for all rows of one source. It ends when no name is left, and for real fields that is
// almost always after one of the first rows.
void remove_names_of(const RowSource& source, const Bitmap& rows, std::set<std::string_view>& names,
                     filter::StopCheck& stop) {
  const bool skip_null = VW_PLANT("engine.null_field_is_unknown");
  const std::vector<uint64_t>& words = rows.words();
  for (size_t w = 0; w < words.size(); ++w) {
    for (uint64_t bits = words[w]; bits != 0; bits &= bits - 1) {
      const auto row = static_cast<uint32_t>(w * 64) + static_cast<uint32_t>(std::countr_zero(bits));
      const ByteSpan metadata = source.metadata(row);
      if (names.empty() || stop.spend(kStepsPerRow + metadata.size())) return;
      remove_names_of(metadata, names, skip_null);
    }
  }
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
  const std::vector<std::string> fields = filter::fields_of(filter);
  std::set<std::string_view> names;  // the ones that no row had until now
  for (const std::string& field : fields) {
    if (field_named(view.schema->fields, field) == nullptr) names.insert(field);
  }
  const std::function<bool()> stop_asked = [&] { return should_stop && should_stop(); };
  filter::StopCheck stop(stop_asked);
  // One pass over the rows for all names together. A filter can have 10,000 names.
  for (size_t i = 0; i < view.sources.size(); ++i) {
    remove_names_of(*view.sources[i], rows.sources[i].visible, names, stop);
  }
  UnknownFields out;
  out.stopped = stop.stopped();
  if (!out.stopped || VW_PLANT("engine.stopped_name_is_unknown")) out.names.assign(names.begin(), names.end());
  return out;
}

Result<const store::VectorField*> vector_field_named(const store::Schema& schema, const std::string& name) {
  const store::VectorField* field = field_named(schema.vectors, name);
  if (field == nullptr) return Status(Code::kNotFound, "there is no vector field " + name);
  return field;
}

}  // namespace vw
