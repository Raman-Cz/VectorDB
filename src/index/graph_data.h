// The memory of a finished graph.
// Promise: every neighbour number is below `nodes`, and a neighbour on level L exists on level L.
// From the entry and the extra starts, the links of level 0 reach every node.
// The build guarantees this, and Graph::read checks it, so a walk needs no check of its own.
// Design: docs/DESIGN.md section 9, "Graph".
#pragma once

#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

#include "index/index.h"
#include "index/scratch.h"

namespace vw::index {

constexpr uint32_t kMaxLinks = 128;
constexpr uint32_t kMaxLevel = 32;

struct GraphData {
  // What the graph was built for.
  Metric metric = Metric::kCosine;
  uint32_t dim = 0;
  uint32_t codes_checksum = 0;
  uint32_t count = 0;  // rows

  uint32_t nodes = 0;  // different vectors
  uint32_t links = 0;  // M
  uint32_t entry = 0;  // where each search starts. It has the highest level
  float recall = 0;      // from the check after the build
  float min_recall = 1;  // what the check asked for

  // Neighbours in blocks of fixed size: first how many, then the numbers, then zeros.
  std::vector<uint32_t> ground;    // level 0: one block of 1 + 2 * links for each node
  std::vector<uint32_t> upper;     // other levels: blocks of 1 + links, one node after the other
  std::vector<uint32_t> upper_at;  // node -> its first block in `upper`
  std::vector<uint8_t> levels;     // node -> its highest level

  // Rows of node n: rows[row_at[n]] to rows[row_at[n + 1]]. Both lists are empty if all vectors
  // differ. Then node n is row n.
  std::vector<uint32_t> row_at;
  std::vector<uint32_t> rows;

  // Nodes that a search with their own vector did not find. Every search starts there too.
  std::vector<uint32_t> starts;
  uint32_t lost = 0;  // nodes that the last check of all nodes still did not find

  mutable ScratchPool scratch;

  uint32_t block_size(uint32_t level) const { return 1 + (level == 0 ? 2 * links : links); }
  size_t block_at(uint32_t node, uint32_t level) const {
    if (level == 0) return static_cast<size_t>(node) * block_size(0);
    return (static_cast<size_t>(upper_at[node]) + level - 1) * block_size(1);
  }
  std::span<uint32_t> block(uint32_t node, uint32_t level) {
    return {(level == 0 ? ground : upper).data() + block_at(node, level), block_size(level)};
  }
  std::span<const uint32_t> neighbours(uint32_t node, uint32_t level) const {
    const uint32_t* block = (level == 0 ? ground : upper).data() + block_at(node, level);
    return {block + 1, block[0]};
  }

  uint32_t first_row(uint32_t node) const { return rows.empty() ? node : rows[row_at[node]]; }
  // Calls f(row) for each row of the node, until f returns false.
  template <class F>
  void for_each_row(uint32_t node, F f) const {
    if (rows.empty()) {
      f(node);
    } else {
      for (uint32_t i = row_at[node]; i < row_at[node + 1] && f(rows[i]); ++i) {}
    }
  }

  // Each start is compared in every search. With more than one node in 20 the graph saves too
  // little work, and something is wrong with the data or its codes.
  bool too_many_starts() const { return starts.size() * uint64_t{20} > nodes; }
  bool trusted() const { return recall >= min_recall && lost == 0 && !too_many_starts(); }

  // Fills upper_at from levels. Returns the number of blocks in `upper`.
  uint64_t place_upper_levels();
};

struct Graph::Data : GraphData {};

inline bool is_cancelled(const std::atomic<bool>* cancel) { return cancel != nullptr && cancel->load(); }

}  // namespace vw::index
