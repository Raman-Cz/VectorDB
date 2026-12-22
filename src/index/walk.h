// The two steps of every graph search, used by the build and by queries.
// Promise: a walk ends, also on a damaged graph, because it compares each node at most once.
// Design: docs/DESIGN.md section 9, docs/DECISIONS.md D17.
//
// `distance(node)` gives a number, lower is closer. `links_of(node, level)` gives the neighbours.
// `may_compare(n)` is asked before n more nodes are compared; false ends the walk at once.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "index/scratch.h"

namespace vw::index {

inline bool closer(const Near& a, const Near& b) { return a.distance < b.distance; }
inline bool farther(const Near& a, const Near& b) { return a.distance > b.distance; }

// Moves to the closest neighbour until no neighbour is closer, on each level from `top` down to
// `last`. False: may_compare ended it.
template <class Distance, class LinksOf, class MayCompare>
bool descend(Near& at, uint32_t top, uint32_t last, const Distance& distance, LinksOf links_of,
             MayCompare may_compare) {
  for (uint32_t level = top; level >= last && level > 0; --level) {
    for (bool moved = true; moved;) {
      moved = false;
      const auto links = links_of(at.node, level);
      if (!may_compare(links.size())) return false;
      for (const uint32_t node : links) distance.prefetch(node);
      for (const uint32_t node : links) {
        const float d = distance(node);
        if (d < at.distance) {
          at = {d, node};
          moved = true;
        }
      }
    }
  }
  return true;
}

inline void add_found(std::vector<Near>& found, uint32_t effort, Near near) {
  if (found.size() >= effort) {
    std::pop_heap(found.begin(), found.end(), closer);
    found.pop_back();
  }
  found.push_back(near);
  std::push_heap(found.begin(), found.end(), closer);
}

// Forgets the walk before this one.
inline void start_walk(Scratch& scratch, uint32_t nodes) {
  scratch.visited.restart(nodes);
  scratch.frontier.clear();
  scratch.found.clear();
}

// Takes a node that the walk meets for the first time. It is refused if `found` is full of closer ones.
template <class Accepts>
void meet(Scratch& scratch, uint32_t effort, Near near, Accepts accepts) {
  if (scratch.found.size() >= effort && !(near.distance < scratch.found.front().distance)) return;
  scratch.frontier.push_back(near);
  std::push_heap(scratch.frontier.begin(), scratch.frontier.end(), farther);
  if (accepts(near.node)) add_found(scratch.found, effort, near);
}

template <class Accepts>
void add_start(Scratch& scratch, uint32_t effort, Near near, Accepts accepts) {
  if (scratch.visited.first_visit(near.node)) meet(scratch, effort, near, accepts);
}

// Walks from the start nodes and leaves the best `effort` accepted nodes in scratch.found.
//
// Only accepted nodes fill `found`, and `found` decides when to stop. So when fewer than `effort`
// nodes are accepted, the walk goes on until it has met every node that it can reach.
template <class Distance, class LinksOf, class Accepts, class MayCompare>
void walk(Scratch& scratch, uint32_t level, uint32_t effort, const Distance& distance, LinksOf links_of,
          Accepts accepts, MayCompare may_compare) {
  VisitedMarks& visited = scratch.visited;
  std::vector<Near>& frontier = scratch.frontier;
  std::vector<Near>& found = scratch.found;
  std::vector<uint32_t>& fresh = scratch.fresh;
  while (!frontier.empty()) {
    const Near next = frontier.front();
    if (found.size() >= effort && next.distance > found.front().distance) return;
    std::pop_heap(frontier.begin(), frontier.end(), farther);
    frontier.pop_back();

    fresh.clear();
    const auto links = links_of(next.node, level);
    for (const uint32_t node : links) visited.prefetch(node);
    for (const uint32_t node : links) {
      if (!visited.first_visit(node)) continue;
      distance.prefetch(node);
      fresh.push_back(node);
    }
    if (!may_compare(fresh.size())) return;
    for (const uint32_t node : fresh) meet(scratch, effort, {distance(node), node}, accepts);
  }
}

}  // namespace vw::index
