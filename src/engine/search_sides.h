// The two halves of a search: by vector and by text. Each one joins all sources of the view.
// Promise: only rows of `rows.matching` are in an answer, best first, and equal scores by id.
// Design: docs/DESIGN.md sections 9 and 10.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "engine/matching.h"

namespace vw {

struct RankedRow {
  RowPlace place;
  float score = 0;
};

// A request whose names and numbers were checked against the schema.
struct SearchPlan {
  const store::VectorField* vector_field = nullptr;  // null: no search by vector
  std::vector<float> query;
  std::vector<std::string> words;                    // empty: no search by text
  std::vector<uint32_t> text_fields;                 // rising, each once
  uint32_t k = 0;                                    // of each side
  uint32_t effort = 0;
  bool exact = false;
};

struct VectorSide {
  std::vector<RankedRow> best;    // at most plan.k
  std::vector<Bitmap> possible;   // for each source: the matching rows with this vector
  uint64_t without_vector = 0;    // matching rows that lack it
  bool used_graph = false;
  bool used_scan = false;
  bool stopped = false;
};
Result<VectorSide> search_by_vector(const CollectionView& view, const SearchPlan& plan, const Matching& rows,
                                    const std::function<bool()>& should_stop);

struct TextSide {
  std::vector<RankedRow> best;    // at most plan.k
  std::vector<Bitmap> possible;   // for each source: the matching rows with at least one word; not all after a stop
  // A stop leaves no hits. Scores that lack some words would be wrong numbers in a wrong order.
  bool stopped = false;
};
Result<TextSide> search_by_text(const CollectionView& view, const SearchPlan& plan, const Matching& rows,
                                const std::function<bool()>& should_stop);

}  // namespace vw
