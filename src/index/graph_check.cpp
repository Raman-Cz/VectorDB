#include "index/graph_check.h"

#include <algorithm>
#include <vector>

#include "base/plant.h"
#include "index/graph_points.h"
#include "index/ranking.h"
#include "index/reach.h"

namespace vw::index {
namespace {

constexpr uint32_t kCheckHits = 10;     // the check measures recall@10
constexpr uint32_t kCheckEffort = 100;  // at this effort (docs/DECISIONS.md D18)
constexpr uint64_t kNoLimit = ~uint64_t{0};
constexpr uint32_t kMostRounds = 10;

std::span<const float> vector_of(const Checked& c, uint32_t node) {
  return {c.vectors.at(c.data.first_row(node)), c.vectors.dim};
}

// The build has checked all sizes, so a search cannot fail here.
SearchResult search(const Checked& c, std::span<const float> query, uint64_t work_limit,
                    const SearchOptions& options) {
  return search_graph(c.graph, c.vectors, c.codes, query, kCheckEffort, work_limit, options).value();
}

// One start for each part of the graph that no path from the entry reaches.
void add_starts_for_closed_parts(GraphData& data) {
  if (data.nodes == 0) return;
  Reach reach(data);
  reach.add(data.entry);
  for (uint32_t node = 0; node < data.nodes; ++node) {
    if (reach.has(node)) continue;
    data.starts.push_back(node);
    reach.add(node);
  }
}

// A better hit is enough. For kDot a longer vector can be the best answer for this one.
//
// A walk follows about kCheckEffort lists of neighbours. A search that needs 16 times as much counts
// as lost. Without this limit, vectors that are made to need many starts could make the work of the
// check grow with the square of the row count.
bool finds_itself(const Checked& c, uint32_t node) {
  const std::span<const float> query = vector_of(c, node);
  const uint64_t work_limit = uint64_t{16} * kCheckEffort * c.data.block_size(0);
  SearchOptions options;
  options.k = 1;
  const SearchResult found = search(c, query, work_limit, options);
  return !found.hits.empty() && found.hits[0].score >= full_score(c.vectors, query.data(), c.data.first_row(node));
}

// Searches each node once. The result is from low to high.
std::vector<uint32_t> find_lost_nodes(const Checked& c) {
  std::vector<uint8_t> lost(c.data.nodes);
  c.pool.parallel_for(c.data.nodes, 64, [&](uint64_t begin, uint64_t end) {
    for (uint64_t node = begin; node < end && !is_cancelled(c.cancel); ++node) {
      VW_PROBE("index.node_searched");
      lost[node] = finds_itself(c, static_cast<uint32_t>(node)) ? 0 : 1;
    }
  });
  std::vector<uint32_t> nodes;
  for (uint32_t node = 0; node < c.data.nodes; ++node) {
    if (lost[node] != 0) nodes.push_back(node);
  }
  return nodes;
}

// Recall of one stored vector as a query. Its own rows are left out: finding them is easy, and a
// user's query is usually not stored.
double check_one(const Checked& c, uint32_t node) {
  Bitmap others(c.vectors.count, true);
  c.data.for_each_row(node, [&](uint32_t row) {
    others.clear(row);
    return true;
  });
  SearchOptions options;
  options.k = kCheckHits;
  options.allowed = &others;
  const std::span<const float> query = vector_of(c, node);
  const std::vector<Hit> exact = scan(c.vectors, &c.codes, query, options).value().hits;
  if (exact.empty()) return 1;
  const std::vector<Hit> found = search(c, query, kNoLimit, options).hits;
  const float bar = exact.back().score;
  const auto good = std::count_if(found.begin(), found.end(), [&](const Hit& hit) { return hit.score >= bar; });
  return static_cast<double>(good) / static_cast<double>(exact.size());
}

// False: cancelled. A start for one node of a lost group usually brings the others back, so each
// node is searched again before it is added.
bool add_lost_nodes(const Checked& c, const std::vector<uint32_t>& lost) {
  std::vector<uint32_t>& starts = c.data.starts;
  const std::vector<uint32_t> before = starts;
  for (const uint32_t node : lost) {
    if (is_cancelled(c.cancel)) return false;
    if (c.data.too_many_starts()) break;
    if (finds_itself(c, node) || std::binary_search(before.begin(), before.end(), node)) continue;
    starts.push_back(node);
  }
  std::sort(starts.begin(), starts.end());
  return true;
}

}  // namespace

bool add_extra_starts(const Checked& c) {
  add_starts_for_closed_parts(c.data);
  // A new start fills the first candidates of every search, and that can push another node out. So
  // the check of all nodes is repeated until it finds nothing.
  for (uint32_t round = 0; round < kMostRounds && !c.data.too_many_starts(); ++round) {
    const std::vector<uint32_t> lost = find_lost_nodes(c);
    if (is_cancelled(c.cancel)) return false;
    if (lost.empty()) c.data.lost = 0;
    if (lost.empty() || VW_PLANT("index.lost_rows_not_starts")) break;
    c.data.lost = static_cast<uint32_t>(lost.size());
    if (!add_lost_nodes(c, lost)) return false;
  }
  return !is_cancelled(c.cancel);
}

bool measure_recall(const Checked& c, const GraphParams& params) {
  const uint32_t queries = std::min(params.check_queries, c.data.nodes);
  std::vector<double> recalls(queries);
  c.pool.parallel_for(queries, 1, [&](uint64_t begin, uint64_t end) {
    for (uint64_t i = begin; i < end && !is_cancelled(c.cancel); ++i) {
      VW_PROBE("index.recall_question");
      // One random node out of each of `queries` equal parts, so that no node is asked twice.
      const uint64_t from = i * c.data.nodes / queries;
      const uint64_t size = (i + 1) * c.data.nodes / queries - from;
      recalls[i] = check_one(c, static_cast<uint32_t>(from + mix(params.seed + i) % size));
    }
  });
  double sum = 0;
  for (const double recall : recalls) sum += recall;
  c.data.recall = queries == 0 ? 1 : static_cast<float>(sum / queries);
  return !is_cancelled(c.cancel);
}

}  // namespace vw::index
