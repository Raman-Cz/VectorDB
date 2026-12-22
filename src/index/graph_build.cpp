#include "index/graph_build.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <mutex>

#include "index/graph_points.h"
#include "index/walk.h"

namespace vw::index {
namespace {

// Nodes that are inserted one after the other, before several threads start. In a very small graph
// it would matter that threads do not see the nodes that others insert at the same time.
constexpr uint32_t kFirstAlone = 256;

class Builder {
 public:
  Builder(const GraphPoints& points, const GraphParams& params, GraphData& data)
      : points_(points), effort_(std::max(params.build_effort, params.links)), data_(data) {}

  void insert(uint32_t node, Scratch& scratch) {
    const uint32_t entry = entry_now();
    const uint32_t top = data_.levels[entry];
    const uint32_t own = data_.levels[node];
    const GraphPoints::From distance(points_, node);
    const auto links_of = [&](uint32_t from, uint32_t level) { return copy_links(from, level, scratch.links); };
    const auto always = [](size_t) { return true; };
    const auto any = [](uint32_t) { return true; };

    Near at{distance(entry), entry};
    descend(at, top, own + 1, distance, links_of, always);
    std::vector<std::vector<Near>> chosen(std::min(top, own) + 1);
    for (size_t level = chosen.size(); level-- > 0;) {
      start_walk(scratch, data_.nodes);
      add_start(scratch, effort_, at, any);
      walk(scratch, static_cast<uint32_t>(level), effort_, distance, links_of, any, always);
      std::sort(scratch.found.begin(), scratch.found.end(), closer);
      at = scratch.found.front();
      chosen[level] = choose(scratch.found, data_.links);
    }
    // From the bottom up: whoever finds this node on one level can already go on below it.
    for (uint32_t level = 0; level < chosen.size(); ++level) {
      connect(node, level, chosen[level]);
      for (const Near& other : chosen[level]) connect(other.node, level, {{{other.distance, node}}});
    }
    if (own > top) offer_entry(node);
  }

 private:
  uint32_t entry_now() {
    std::lock_guard guard(entry_mutex_);
    return data_.entry;
  }
  void offer_entry(uint32_t node) {
    std::lock_guard guard(entry_mutex_);
    if (data_.levels[node] > data_.levels[data_.entry]) data_.entry = node;
  }

  std::mutex& lock_of(uint32_t node) { return locks_[node % locks_.size()]; }

  std::span<const uint32_t> copy_links(uint32_t node, uint32_t level, std::vector<uint32_t>& copy) {
    std::lock_guard guard(lock_of(node));
    const std::span<const uint32_t> links = data_.neighbours(node, level);
    copy.assign(links.begin(), links.end());
    return copy;
  }

  // Takes the closest candidate, then each next one that is closer to the new node than to every
  // node taken before. Links then point in different directions. `candidates` is sorted. A tie is
  // refused: nodes with equal codes would otherwise link only to each other.
  std::vector<Near> choose(std::span<const Near> candidates, size_t limit) const {
    std::vector<Near> chosen;
    chosen.reserve(limit);
    for (const Near& candidate : candidates) {
      if (chosen.size() == limit) break;
      const GraphPoints::From distance(points_, candidate.node);
      const bool useful = std::all_of(chosen.begin(), chosen.end(), [&](const Near& taken) {
        return candidate.distance < distance(taken.node);
      });
      if (useful) chosen.push_back(candidate);
    }
    return chosen;
  }

  // Adds links to the list of `node`. If the list is full, the best choice of old and new stays.
  void connect(uint32_t node, uint32_t level, std::span<const Near> added) {
    std::lock_guard guard(lock_of(node));
    const std::span<uint32_t> block = data_.block(node, level);
    const std::span<uint32_t> list = block.subspan(1);
    if (block[0] + added.size() <= list.size()) {
      for (const Near& near : added) list[block[0]++] = near.node;
      return;
    }
    const GraphPoints::From distance(points_, node);
    std::vector<Near> candidates(added.begin(), added.end());
    for (const uint32_t old : list.first(block[0])) candidates.push_back({distance(old), old});
    std::sort(candidates.begin(), candidates.end(), closer);
    const std::vector<Near> kept = choose(candidates, list.size());
    std::fill(block.begin(), block.end(), 0U);  // unused places hold zero, also in the file
    for (const Near& near : kept) list[block[0]++] = near.node;
  }

  const GraphPoints& points_;
  const uint32_t effort_;
  GraphData& data_;
  std::mutex entry_mutex_;              // protects data_.entry
  std::array<std::mutex, 4096> locks_;  // lock n protects the lists of all nodes with node % 4096 == n
};

// Each level holds about one in `links` nodes of the level below.
void draw_levels(const GraphParams& params, GraphData& data) {
  data.levels.resize(data.nodes);
  const double factor = 1 / std::log(static_cast<double>(params.links));
  for (uint32_t node = 0; node < data.nodes; ++node) {
    const double uniform = (static_cast<double>(mix(mix(params.seed) + node) >> 11) + 1) * 0x1p-53;  // above 0
    data.levels[node] = static_cast<uint8_t>(std::min(-std::log(uniform) * factor, static_cast<double>(kMaxLevel)));
  }
}

}  // namespace

bool build_links(const VectorSet& vectors, const CodeSet& codes, const GraphParams& params, ThreadPool& pool,
                 const std::atomic<bool>* cancel, GraphData& data) {
  data.links = params.links;
  draw_levels(params, data);
  data.ground.assign(static_cast<size_t>(data.nodes) * data.block_size(0), 0);
  data.upper.assign(data.place_upper_levels() * data.block_size(1), 0);
  if (data.nodes == 0) return true;

  const GraphPoints points(vectors, codes, data);
  const std::vector<uint32_t> order = points.insert_order(params.seed);
  data.entry = order[0];
  // The locks take 256 KiB, too much for the stack of a small thread.
  const auto builder = std::make_unique<Builder>(points, params, data);
  std::atomic<bool> cancelled{false};
  const auto insert = [&](uint64_t begin, uint64_t end) {
    ScratchPool::Lease scratch = data.scratch.take();
    for (uint64_t i = begin; i < end && !cancelled; ++i) {
      if (cancel != nullptr && cancel->load()) {
        cancelled = true;
      } else {
        builder->insert(order[i], *scratch);
      }
    }
  };
  const uint64_t alone = std::min<uint64_t>(data.nodes, kFirstAlone);
  insert(1, alone);
  pool.parallel_for(data.nodes - alone, 16, [&](uint64_t begin, uint64_t end) { insert(alone + begin, alone + end); });
  return !cancelled;
}

}  // namespace vw::index
