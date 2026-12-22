#include <algorithm>
#include <string>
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

constexpr uint64_t kNoLimit = ~uint64_t{0};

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
              const SearchOptions& options, uint64_t work_limit)
      : graph_(graph), vectors_(vectors), query_(query), options_(options), work_limit_(work_limit),
        question_(options) {
    if (VW_PLANT("index.work_limit_ignored")) work_limit_ = kNoLimit;
  }

  SearchResult run(const QueryDistance& distance, uint32_t effort) {
    ScratchPool::Lease lease = graph_.scratch.take();
    Scratch& scratch = *lease;
    start_walk(scratch, graph_.nodes);
    if (options_.allowed == nullptr || VW_PLANT("index.filter_does_not_decide_stop")) {
      find(scratch, distance, effort, [](uint32_t) { return true; });
    } else {
      find(scratch, distance, effort, [this](uint32_t node) { return allowed(node); });
    }
    if (!result_.gave_up) rank(scratch.found);
    result_.stopped = question_.stopped();
    return std::move(result_);
  }

 private:
  bool allowed(uint32_t node) {
    bool any = false;
    graph_.for_each_row(node, [&](uint32_t row) {
      any = options_.allowed->test(row);
      return !any && !question_.stop(1);
    });
    return any;
  }

  // Asked before `more` nodes are compared by code. False ends the walk.
  bool may_compare(uint64_t more) {
    if (more > work_limit_ - result_.visited) {
      result_.gave_up = true;
      return false;
    }
    if (question_.stop(more)) return false;
    result_.visited += more;
    return true;
  }

  // Leaves the best `effort` accepted nodes in scratch.found.
  template <class Accepts>
  void find(Scratch& scratch, const QueryDistance& distance, uint32_t effort, Accepts accepts) {
    const auto may = [this](uint64_t more) { return may_compare(more); };
    const auto links_of = [this](uint32_t node, uint32_t level) { return graph_.neighbours(node, level); };
    if (!may(1)) return;
    const Near entry{distance(graph_.entry), graph_.entry};
    Near at = entry;
    descend(at, graph_.levels[graph_.entry], 1, distance, links_of, may);
    if (result_.gave_up) return;
    // The entry and the extra starts together reach every node, so a complete walk meets all of them.
    add_start(scratch, effort, at, accepts);
    add_start(scratch, effort, entry, accepts);
    if (!VW_PLANT("index.starts_not_used")) {
      const std::vector<uint32_t>& starts = graph_.starts;
      for (size_t i = 0; i < starts.size(); ++i) {
        if (i + 4 < starts.size()) distance.prefetch(starts[i + 4]);
        if (!may(1)) return;
        add_start(scratch, effort, {distance(starts[i]), starts[i]}, accepts);
      }
    }
    if (!question_.stopped()) walk(scratch, 0, effort, distance, links_of, accepts, may);
  }

  // Compares the vectors of the found nodes in full, the closest first. The rows of one node are
  // equal, so one comparison gives the score of all of them. After a stop, k rows are enough.
  void rank(std::vector<Near>& found) {
    std::sort(found.begin(), found.end(), closer);
    TopK top(options_);
    uint64_t rows = 0;
    const auto enough = [&] { return question_.stopped() && rows >= options_.k; };
    for (size_t i = 0; i < found.size() && !enough(); ++i) {
      if (i + 4 < found.size()) __builtin_prefetch(vectors_.at(graph_.first_row(found[i + 4].node)));
      const float score = full_score(vectors_, query_.data(), graph_.first_row(found[i].node));
      ++result_.full_checks;
      graph_.for_each_row(found[i].node, [&](uint32_t row) {
        question_.stop(1);
        if (options_.allowed == nullptr || options_.allowed->test(row)) {
          top.add({row, score});
          ++rows;
        }
        return !enough();
      });
    }
    result_.hits = top.take();
  }

  const GraphData& graph_;
  const VectorSet& vectors_;
  const std::span<const float> query_;
  const SearchOptions& options_;
  uint64_t work_limit_;
  StopQuestion question_;
  SearchResult result_;
};

}  // namespace

Result<SearchResult> search_graph(const Graph& graph, const VectorSet& vectors, const CodeSet& codes,
                                  std::span<const float> query, uint32_t effort, uint64_t work_limit,
                                  const SearchOptions& options) {
  VW_TRY(check_search(vectors, &codes, query, options));
  const GraphData& data = *graph.data_;
  if (data.count != vectors.count || data.dim != vectors.dim || data.metric != vectors.metric) {
    return invalid("the graph has " + std::to_string(data.count) + " rows of " + std::to_string(data.dim) +
                   " numbers, the vectors have " + std::to_string(vectors.count) + " rows of " +
                   std::to_string(vectors.dim) + ", or the metrics differ");
  }
  if (options.k == 0 || data.nodes == 0) return SearchResult{};
  const QueryDistance distance(data, codes, query);
  return GraphSearch(data, vectors, query, options, work_limit).run(distance, std::max(effort, options.k));
}

}  // namespace vw::index
