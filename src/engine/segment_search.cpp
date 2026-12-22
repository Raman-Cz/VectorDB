// Vector search in one segment: the graph if it is cheaper, else the scan.
#include "base/plant.h"
#include "engine/graph_plan.h"
#include "engine/segment_rows.h"

namespace vw {
namespace {

// The hits of the graph, or nothing if a scan is needed: the graph costs more, it passed its work
// limit, or it found too few rows.
Result<std::optional<index::SearchResult>> try_graph(const index::Graph& graph, const SegmentVectors& vectors,
                                                     const VectorQuery& query, uint32_t matches,
                                                     const index::SearchOptions& options) {
  using Answer = std::optional<index::SearchResult>;
  const GraphPlan plan = plan_graph(vectors.set.count, matches, std::max(query.effort, query.k));
  if (!plan.use_graph) return Answer();
  VW_ASSIGN(index::SearchResult found, index::search_graph(graph, vectors.set, vectors.codes, query.vector, query.effort,
                                                           plan.work_limit, options));
  if (found.gave_up) {
    VW_PROBE("engine.graph_gave_up");
    if (!VW_PLANT("engine.empty_graph_answer_accepted")) return Answer();
  } else if (!found.stopped && found.hits.size() < std::min(query.k, matches)) {
    VW_PROBE("engine.graph_found_too_few");
    if (!VW_PLANT("engine.short_graph_answer_accepted")) return Answer();
  }
  return Answer(std::move(found));
}

}  // namespace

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
  if (!VW_PLANT("engine.ties_in_segment_by_row")) {
    options.tie_before = [&](uint32_t a, uint32_t b) { return id(row_of(a)) < id(row_of(b)); };
  }
  options.should_stop = query.should_stop;
  std::optional<index::SearchResult> found;
  const auto graph = graphs_.find(query.field);
  const bool may_use_graph = graph != graphs_.end() && (!query.exact || VW_PLANT("engine.exact_uses_graph")) &&
                             (graph->second.second->trusted() || VW_PLANT("engine.untrusted_graph_used"));
  if (may_use_graph) {
    VW_ASSIGN(found, try_graph(*graph->second.second, *vectors, query, matches, options));
  }
  answer.used_graph = found.has_value();
  if (!found) {
    VW_ASSIGN(found, index::scan(vectors->set, &vectors->codes, query.vector, options));
  }
  answer.stopped = found->stopped;
  for (const index::Hit& hit : found->hits) answer.hits.push_back({row_of(hit.slot), hit.score});
  return answer;
}

}  // namespace vw
