// Working memory for walks through a graph, kept between searches.
// Promise: two walks never share a Scratch. After the first few searches a walk allocates nothing.
// Design: docs/DESIGN.md section 9, "Graph".
#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "base/plant.h"

namespace vw::index {

struct Near {
  float distance;  // lower is closer
  uint32_t node;
};

// Which nodes a walk has met. Starting again costs one addition, except once in 65,535 times.
class VisitedMarks {
 public:
  void restart(uint32_t nodes) {
    if (marks_.size() < nodes) marks_.resize(nodes);
    if (++round_ == 0) {
      std::fill(marks_.begin(), marks_.end(), uint16_t{0});
      round_ = 1;
    }
  }
  // True only for the first call with this node since restart().
  bool first_visit(uint32_t node) {
    if (marks_[node] == round_) return false;
    marks_[node] = round_;
    return true;
  }
  void prefetch(uint32_t node) const { __builtin_prefetch(marks_.data() + node); }

 private:
  std::vector<uint16_t> marks_;
  uint16_t round_ = 0;
};

struct Scratch {
  VisitedMarks visited;
  std::vector<Near> frontier;   // a heap of nodes to walk from, the closest in front
  std::vector<Near> found;      // a heap of the best accepted nodes, the farthest in front
  std::vector<uint32_t> fresh;  // neighbours of one node that the walk meets for the first time
  std::vector<uint32_t> links;  // a copy of one neighbour list, used by the build
};

class ScratchPool {
 public:
  // Gives the scratch back when it is destroyed.
  class Lease {
   public:
    Lease(ScratchPool& pool, std::unique_ptr<Scratch> scratch) : pool_(pool), scratch_(std::move(scratch)) {}
    ~Lease() {  // take() has made the room, so this allocates nothing and cannot throw
      std::lock_guard guard(pool_.mutex_);
      pool_.free_.push_back(std::move(scratch_));
    }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    Scratch& operator*() { return *scratch_; }

   private:
    ScratchPool& pool_;
    std::unique_ptr<Scratch> scratch_;
  };

  Lease take() {
    std::unique_ptr<Scratch> scratch;
    {
      std::lock_guard guard(mutex_);
      if (!free_.empty()) {
        scratch = std::move(free_.back());
        free_.pop_back();
      } else {
        if (!VW_PLANT("index.no_room_for_the_scratch")) free_.reserve(made_ + 1);
        ++made_;
      }
    }
    if (scratch == nullptr) scratch = std::make_unique<Scratch>();
    return {*this, std::move(scratch)};
  }

 private:
  std::mutex mutex_;  // protects the members below
  std::vector<std::unique_ptr<Scratch>> free_;  // has room for all that were made
  size_t made_ = 0;
};

}  // namespace vw::index
