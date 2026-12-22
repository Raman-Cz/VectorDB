#include <algorithm>
#include <vector>

#include "base/plant.h"
#include "index/check.h"
#include "index/code_math.h"
#include "index/graph_data.h"
#include "index/kernels.h"
#include "index/ranking.h"
#include "index/walk.h"

namespace vw::index {
namespace {

constexpr uint64_t kListsPerQuestion = 64;  // neighbour lists between two calls of should_stop

// How far a query is from a node, by code. Only the order matters, so what is equal for all rows is
// left out: for kDot the product with the mean, for the others the length of the query.
class QueryDistance {
 public:
  QueryDistance(const GraphData& graph, const CodeSet& codes, std::span<const float> query)
      : graph_(graph), codes_(codes), query_(codes, query), is_product_(codes.metric == Metric::kDot) {}

  float operator()(uint32_t node) const {
    const uint32_t slot = graph_.first_row(node);
    const float product =
        codes_.scales[slot] * static_cast<float>(dot(query_.codes.data(), code(slot), codes_.dim));
    if (is_product_) return -product;
    return codes_.lengths[slot] * codes_.lengths[slot] - 2 * query_.facts.scale * product;
  }
  void prefetch(uint32_t node) const {
    const uint32_t slot = graph_.first_row(node);
    __builtin_prefetch(code(slot));
    __builtin_prefetch(&codes_.scales[slot]);
    if (!is_product_) __builtin_prefetch(&codes_.lengths[slot]);
  }

 private:
  const int8_t* code(uint32_t slot) const { return codes_.codes.data() + static_cast<size_t>(slot) * codes_.dim; }

  const GraphData& graph_;
  const CodeSet& codes_;
  const QueryCodes query_;
  const bool is_product_;
};

class GraphSearch {
 public:
  GraphSearch(const GraphData& graph, const VectorSet& vectors, std::span<const float> query,
              const SearchOptions& options)
      : graph_(graph), vectors_(vectors), query_(query), options_(options) {}

  SearchResult run(const QueryDistance& distance, uint32_t effort, uint64_t work_limit) {
    ScratchPool::Lease lease = graph_.scratch.take();
    Scratch& scratch = *lease;
    start_walk(scratch, graph_.nodes);
    if (VW_PLANT("index.work_limit_ignored")) work_limit = ~uint64_t{0};
    // The unreachable nodes are compared in every search, so they count as work from the start.
    const uint64_t always = graph_.unreachable.size();
    result_.gave_up = always > work_limit;
    if (!result_.gave_up) find(scratch, distance, effort, work_limit - always);
    if (result_.gave_up) return std::move(result_);

    // `unreachable` lists what a walk from the entry cannot meet. The walk also starts at a second
    // node, and from there it can meet some of them. The marks keep a node from being ranked twice.
    scratch.visited.restart(graph_.nodes);
    TopK top(options_);
    rank(scratch.found, scratch.visited, top);
    if (!VW_PLANT("index.unreachable_not_added")) rank(graph_.unreachable, scratch.visited, top);
    result_.hits = top.take();
    return std::move(result_);
  }

 private:
  bool allowed(uint32_t node) const {
    if (options_.allowed == nullptr) return true;
    bool any = false;
    graph_.for_each_row(node, [&](uint32_t row) { any = any || options_.allowed->test(row); });
    return any;
  }

  void find(Scratch& scratch, const QueryDistance& distance, uint32_t effort, uint64_t work_limit) {
    uint64_t lists = 0;
    const auto may_compare = [&](size_t more) {
      if (more > work_limit - result_.visited) {
        result_.gave_up = true;
      } else if (++lists % kListsPerQuestion == 0 && options_.should_stop && options_.should_stop()) {
        result_.stopped = true;
      } else {
        result_.visited += more;
        return true;
      }
      return false;
    };
    const auto links_of = [&](uint32_t node, uint32_t level) { return graph_.neighbours(node, level); };
    if (!may_compare(1)) return;
    const Near entry{distance(graph_.entry), graph_.entry};
    Near at = entry;
    if (!descend(at, graph_.levels[graph_.entry], 1, distance, links_of, may_compare) && result_.gave_up) return;

    const auto search_from = [&](auto accepts) {
      // Starting at the entry too makes a complete walk meet every node that is not in `unreachable`.
      add_start(scratch, effort, at, accepts);
      add_start(scratch, effort, entry, accepts);
      if (!result_.stopped) walk(scratch, 0, effort, distance, links_of, accepts, may_compare);
    };
    if (options_.allowed == nullptr || VW_PLANT("index.filter_does_not_decide_stop")) {
      search_from([](uint32_t) { return true; });
    } else {
      search_from([this](uint32_t node) { return allowed(node); });
    }
  }

  static uint32_t node_of(const Near& near) { return near.node; }
  static uint32_t node_of(uint32_t node) { return node; }

  // Compares the vectors of these nodes in full. The rows of one node are equal, so one comparison
  // gives the score of all of them.
  template <class List>
  void rank(const List& nodes, VisitedMarks& ranked, TopK& top) {
    for (size_t i = 0; i < nodes.size(); ++i) {
      if (i + 4 < nodes.size()) __builtin_prefetch(vectors_.at(graph_.first_row(node_of(nodes[i + 4]))));
      const uint32_t node = node_of(nodes[i]);
      if (!allowed(node) || (!ranked.first_visit(node) && !VW_PLANT("index.node_ranked_twice"))) continue;
      const float score = full_score(vectors_, query_.data(), graph_.first_row(node));
      ++result_.full_checks;
      graph_.for_each_row(node, [&](uint32_t row) {
        if (options_.allowed == nullptr || options_.allowed->test(row)) top.add({row, score});
      });
    }
  }

  const GraphData& graph_;
  const VectorSet& vectors_;
  const std::span<const float> query_;
  const SearchOptions& options_;
  SearchResult result_;
};

}  // namespace

Result<SearchResult> search_graph(const Graph& graph, const VectorSet& vectors, const CodeSet& codes,
                                  std::span<const float> query, uint32_t effort, uint64_t work_limit,
                                  const SearchOptions& options) {
  VW_TRY(check_search(vectors, &codes, query, options));
  const GraphData& data = *graph.data_;
  if (data.count != vectors.count) {
    return invalid("the graph has " + std::to_string(data.count) + " rows, but the vectors have " +
                   std::to_string(vectors.count));
  }
  if (options.k == 0 || data.nodes == 0) return SearchResult{};
  const QueryDistance distance(data, codes, query);
  return GraphSearch(data, vectors, query, options).run(distance, std::max(effort, options.k), work_limit);
}

}  // namespace vw::index
