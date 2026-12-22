#include <algorithm>
#include <memory>
#include <string>

#include "base/plant.h"
#include "index/check.h"
#include "index/copies.h"
#include "index/graph_build.h"
#include "index/graph_data.h"
#include "index/graph_points.h"

namespace vw::index {
namespace {

constexpr uint32_t kCheckHits = 10;     // the check measures recall@10
constexpr uint32_t kCheckEffort = 100;  // at this effort (docs/DECISIONS.md D18)

Status cancelled() { return {Code::kResourceExhausted, "cancelled"}; }

Status check_params(const GraphParams& params) {
  if (params.links < 2 || params.links > kMaxLinks) {
    return invalid("links must be 2 to " + std::to_string(kMaxLinks));
  }
  if (params.build_effort == 0) return invalid("build_effort must be at least 1");
  return {};
}

// The nodes that no walk on level 0 meets when it starts at the entry. Each search starts there
// too, so every other node is within its reach.
std::vector<uint32_t> find_unreachable(const GraphData& data) {
  std::vector<uint32_t> missing;
  if (data.nodes == 0) return missing;
  Bitmap met(data.nodes);
  std::vector<uint32_t> open{data.entry};
  met.set(data.entry);
  while (!open.empty()) {
    const uint32_t node = open.back();
    open.pop_back();
    for (const uint32_t next : data.neighbours(node, 0)) {
      if (met.test(next)) continue;
      met.set(next);
      open.push_back(next);
    }
  }
  met.flip();
  met.for_each([&](uint32_t node) { missing.push_back(node); });
  return missing;
}

// Recall of one stored vector as a query. Its own rows are left out: finding them is easy, and a
// user's query is usually not stored.
Result<double> check_one(const Graph& graph, const GraphData& data, const VectorSet& vectors, const CodeSet& codes,
                         uint32_t node) {
  Bitmap others(vectors.count, true);
  data.for_each_row(node, [&](uint32_t row) { others.clear(row); });
  SearchOptions options;
  options.k = kCheckHits;
  options.allowed = &others;
  const std::span<const float> query(vectors.at(data.first_row(node)), vectors.dim);
  VW_ASSIGN(const SearchResult exact, scan(vectors, &codes, query, options));
  VW_ASSIGN(const SearchResult found, search_graph(graph, vectors, codes, query, kCheckEffort, ~uint64_t{0}, options));
  if (exact.hits.empty()) return 1.0;
  const float bar = exact.hits.back().score;
  const auto good =
      std::count_if(found.hits.begin(), found.hits.end(), [&](const Hit& hit) { return hit.score >= bar; });
  return static_cast<double>(good) / static_cast<double>(exact.hits.size());
}

}  // namespace

uint64_t GraphData::place_upper_levels() {
  upper_at.resize(nodes);
  uint64_t blocks = 0;
  for (uint32_t node = 0; node < nodes; ++node) {
    upper_at[node] = static_cast<uint32_t>(blocks);
    blocks += levels[node];
  }
  return blocks;
}

Graph::Graph(std::unique_ptr<Data> data) : data_(std::move(data)) {}
Graph::~Graph() = default;
Graph::Graph(Graph&&) noexcept = default;
Graph& Graph::operator=(Graph&&) noexcept = default;

Result<Graph> Graph::build(const VectorSet& vectors, const CodeSet& codes, const GraphParams& params, ThreadPool& pool,
                           const std::atomic<bool>* cancel) {
  VW_TRY(check_codes(vectors, codes));
  VW_TRY(check_params(params));
  auto data = std::make_unique<Data>();
  data->count = vectors.count;
  group_copies(vectors, pool, *data);
  if (!build_links(vectors, codes, params, pool, cancel, *data)) return cancelled();
  data->unreachable = find_unreachable(*data);

  Graph graph(std::move(data));
  GraphData& built = *graph.data_;
  const uint32_t queries = std::min(params.check_queries, built.nodes);
  std::vector<Result<double>> recalls(queries, 0.0);
  pool.parallel_for(queries, 1, [&](uint64_t begin, uint64_t end) {
    for (uint64_t i = begin; i < end; ++i) {
      if (cancel != nullptr && cancel->load()) return;
      // One random node out of each of `queries` equal parts, so that no node is asked twice.
      const uint64_t from = i * built.nodes / queries;
      const uint64_t size = (i + 1) * built.nodes / queries - from;
      recalls[i] = check_one(graph, built, vectors, codes, static_cast<uint32_t>(from + mix(params.seed + i) % size));
    }
  });
  if (cancel != nullptr && cancel->load()) return cancelled();
  double sum = 0;
  for (const Result<double>& recall : recalls) {
    VW_TRY(recall.status());
    sum += recall.value();
  }
  built.recall = queries == 0 ? 0 : static_cast<float>(sum / queries);
  built.trusted = built.nodes == 0 || built.recall >= params.min_recall || VW_PLANT("index.poor_graph_trusted");
  return graph;
}

bool Graph::trusted() const { return data_->trusted; }
float Graph::checked_recall() const { return data_->recall; }
uint32_t Graph::nodes() const { return data_->nodes; }
uint32_t Graph::unreachable() const { return static_cast<uint32_t>(data_->unreachable.size()); }

uint64_t Graph::memory_bytes() const {
  const GraphData& d = *data_;
  return d.levels.size() + sizeof(uint32_t) * (d.ground.size() + d.upper.size() + d.upper_at.size() + d.row_at.size() +
                                               d.rows.size() + d.unreachable.size());
}

}  // namespace vw::index
