// The rules of a manifest and of its schemas, written a second time from the comments in
// src/store/manifest.h and src/store/schema.h. So a rule that is missing in the engine shows.
#pragma once

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "store/manifest.h"

namespace vw::fuzz {

// Collects the numbers of one kind. Each may come once, and it is above 0 and below the next one.
class Numbers {
 public:
  explicit Numbers(uint64_t next) : next_(next) {}
  void take(uint64_t number) { right_ = seen_.insert(number).second && number > 0 && number < next_ && right_; }
  bool right() const { return right_; }

 private:
  uint64_t next_;
  std::set<uint64_t> seen_;
  bool right_ = true;
};

template <class Fields>
bool has_right_names(const Fields& fields, size_t most) {
  std::set<std::string> names;
  for (const auto& field : fields) {
    if (field.name.empty() || field.name.size() > 512) return false;
    names.insert(field.name);
  }
  return fields.size() <= most && names.size() == fields.size();
}

inline bool is_right(const store::Schema& schema) {
  Numbers ids(schema.next_field_id);
  bool has_default = schema.default_vector == 0;
  for (const store::VectorField& field : schema.vectors) {
    if (field.dim == 0 || field.dim > 8192 || field.model.size() > 512) return false;
    has_default = has_default || field.id == schema.default_vector;
    ids.take(field.id);
  }
  for (const store::TextField& field : schema.texts) ids.take(field.id);
  for (const store::IndexedField& field : schema.fields) ids.take(field.id);
  return ids.right() && has_default && has_right_names(schema.vectors, 16) && has_right_names(schema.texts, 256) &&
         has_right_names(schema.fields, 256);
}

inline bool has_right_marks(const store::SegmentEntry& segment) {
  for (size_t i = 0; i < segment.marks.size(); ++i) {
    if (segment.marks[i] >= segment.row_count || (i > 0 && segment.marks[i] <= segment.marks[i - 1])) return false;
  }
  return !segment.marks.empty() || segment.oldest_mark_ms == 0;
}

// A graph belongs to a vector field, or to a dropped field: a number that was given out and that no
// field has now.
inline bool has_right_graphs(const store::SegmentEntry& segment, const store::Schema& schema) {
  return std::ranges::all_of(segment.graphs, [&](const auto& graph) {
    const auto is_it = [&](const auto& field) { return field.id == graph.first; };
    if (std::ranges::any_of(schema.texts, is_it) || std::ranges::any_of(schema.fields, is_it)) return false;
    return graph.first > 0 && graph.first < schema.next_field_id;
  });
}

inline bool is_right(const store::Manifest& manifest) {
  Numbers collections(manifest.next_collection);
  Numbers files(manifest.next_file_number);
  for (const store::Schema& schema : manifest.schemas) {
    if (!is_right(schema)) return false;
    collections.take(schema.collection);
  }
  if (manifest.oldest_log != 0) files.take(manifest.oldest_log);
  for (const store::SegmentEntry& segment : manifest.segments) {
    files.take(segment.number);
    for (const auto& [field, number] : segment.graphs) files.take(number);
    const auto schema = std::ranges::find(manifest.schemas, segment.collection, &store::Schema::collection);
    if (schema == manifest.schemas.end() || !has_right_marks(segment) || !has_right_graphs(segment, *schema)) return false;
  }
  for (const uint64_t number : {manifest.generation, manifest.epoch, manifest.next_file_number, manifest.next_collection, manifest.flushed_seq,
                                manifest.durable_group}) {
    if (number > uint64_t{1} << 62) return false;
  }
  return collections.right() && files.right() && has_right_names(manifest.schemas, manifest.schemas.size()) && manifest.first_group > 0 &&
         manifest.first_group <= manifest.durable_group + 1 && manifest.purge_completed <= manifest.purge_started &&
         manifest.purge_started <= manifest.flushed_seq;
}

}  // namespace vw::fuzz
