#include <memory>
#include <string>

#include "base/plant.h"
#include "index/check.h"
#include "index/copies.h"
#include "index/graph_build.h"
#include "index/graph_check.h"
#include "index/graph_data.h"

namespace vw::index {
namespace {

Status cancelled() { return {Code::kResourceExhausted, "cancelled"}; }

Status check_params(const GraphParams& params) {
  if (params.links < 2 || params.links > kMaxLinks) {
    return invalid("links must be 2 to " + std::to_string(kMaxLinks));
  }
  if (params.build_effort == 0) return invalid("build_effort must be at least 1");
  if (params.check_queries == 0) return invalid("check_queries must be at least 1");
  // Also refuses NaN, because each comparison with NaN is false.
  if (!(params.min_recall >= 0 && params.min_recall <= 1)) return invalid("min_recall must be 0 to 1");
  return {};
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
  data->metric = vectors.metric;
  data->dim = vectors.dim;
  data->codes_checksum = codes.checksum();
  data->count = vectors.count;
  data->min_recall = params.min_recall;
  if (!group_copies(vectors, pool, cancel, *data)) return cancelled();
  if (!build_links(vectors, codes, params, pool, cancel, *data)) return cancelled();

  Graph graph(std::move(data));
  const Checked checked{graph, *graph.data_, vectors, codes, pool, cancel};
  if (!add_extra_starts(checked) || !measure_recall(checked, params)) return cancelled();
  return graph;
}

bool Graph::trusted() const { return data_->trusted() || VW_PLANT("index.poor_graph_trusted"); }
float Graph::checked_recall() const { return data_->recall; }
uint32_t Graph::nodes() const { return data_->nodes; }
uint32_t Graph::extra_starts() const { return static_cast<uint32_t>(data_->starts.size()); }

uint64_t Graph::memory_bytes() const {
  const GraphData& d = *data_;
  return d.levels.size() + sizeof(uint32_t) * (d.ground.size() + d.upper.size() + d.upper_at.size() + d.row_at.size() +
                                               d.rows.size() + d.starts.size());
}

}  // namespace vw::index
