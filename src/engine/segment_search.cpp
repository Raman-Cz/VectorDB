// Vector search in one segment.
#include "base/plant.h"
#include "engine/segment_rows.h"

namespace vw {

Result<VectorAnswer> Segment::search_vector(const VectorQuery& query, const Bitmap& allowed) const {
  if (allowed.size() != row_count()) return invalid("the filter does not have one bit for each row of the segment");
  VectorAnswer answer;
  const SegmentVectors* vectors = rows_->vectors_of(query.field);
  if (vectors == nullptr) return answer;

  // Slots count only the rows that have a vector.
  const std::vector<uint32_t>& rows = vectors->column->rows;
  Bitmap slots(vectors->set.count);
  if (rows.empty()) {
    slots = allowed;
  } else {
    for (uint32_t slot = 0; slot < slots.size(); ++slot) {
      if (allowed.test(rows[slot])) slots.set(slot);
    }
  }
  const uint32_t matches = slots.count();
  if (matches == 0) return answer;
  const bool slot_is_row = rows.empty() || VW_PLANT("engine.slot_used_as_row");
  const auto row_of = [&](uint32_t slot) { return slot_is_row ? slot : rows[slot]; };

  index::SearchOptions options;
  options.k = query.k;
  options.allowed = matches == slots.size() ? nullptr : &slots;
  options.tie_before = [&](uint32_t a, uint32_t b) { return id(row_of(a)) < id(row_of(b)); };
  options.should_stop = query.should_stop;
  VW_ASSIGN(const index::SearchResult found, index::scan(vectors->set, &vectors->codes, query.vector, options));
  answer.stopped = found.stopped;
  for (const index::Hit& hit : found.hits) answer.hits.push_back({row_of(hit.slot), hit.score});
  return answer;
}

}  // namespace vw
