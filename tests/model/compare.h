// Compares an answer of the engine with the model. Every function returns the first difference
// as text, or "" if there is none.
//
// Scores. The model counts in 64-bit numbers, and the engine in 32-bit numbers. So:
// - A score may differ by 1e-5 for cosine, by 1e-5 times both lengths for dot and l2, and by
//   1e-5 times the score for text. Another order of rows is accepted only inside this range.
// - The order must fit the scores that the engine itself reports: falling, and equal scores by id.
// - Rows with equal vectors, or with equal word counts and text lengths, must have exactly the
//   same score. For them the order by id is therefore checked without any tolerance.
// - Hybrid: the range above gives each row a best and a worst rank. The fused score must lie
//   between the two sums. Without close scores this is one exact value.
//
// Weaker rules for answers that say `exact: false`:
// - From a graph: every row matches, scores and order are right, and `expected`, the number of
//   rows, `rows_without_vector` and `unknown_fields` are still exact. A better row may be missing.
// - Stopped by the time limit: every row matches, vector scores and the order are right, and no
//   count is higher than the true one. Text scores and fused scores are not compared.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "model/model.h"

namespace vw::model {

// Everything that a client can read, from stats() and list().
struct Dump {
  struct Part {
    CollectionStats stats;
    std::vector<Row> rows;
    bool texts_unreadable = false;  // only after damage
    bool rows_unreadable = false;
  };
  Stats stats;
  std::map<std::string, Part> collections;
};

std::string difference_in_row(const Row& want, const CollectionSpec& spec, const Include& include, const Row& got);
std::string difference_in_spec(const CollectionSpec& want, const CollectionSpec& got);
std::string difference_in_state(const Model& want, const Dump& got);
std::string difference_in_list(const ListAnswer& want, const ListRequest& request, const CollectionSpec& spec,
                               const ListResult& got);
std::string difference_in_search(const SearchAnswer& want, const SearchRequest& request,
                                 const ModelCollection& collection, const SearchResponse& got);

}  // namespace vw::model
