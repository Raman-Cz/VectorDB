// The list of the best k rows.
// Promise: the highest score comes first, and equal scores are ordered by id bytes. This is the
// one place where the engine orders hits.
// Design: docs/DESIGN.md section 9, "Joining".
#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace vw {

// `Hit` has a member `score`. `IdOf` gives the id of a hit as a string_view.
template <class Hit, class IdOf>
class BestRows {
 public:
  BestRows(uint32_t k, IdOf id_of, bool ignore_ids = false) : k_(k), better_{std::move(id_of), ignore_ids} {}

  // False: the hit is not among the best k. Then no later hit of a sorted list can be.
  bool add(const Hit& hit) {
    if (hits_.size() == k_) {
      if (k_ == 0 || !better_(hit, hits_.front())) return false;
      std::pop_heap(hits_.begin(), hits_.end(), better_);
      hits_.pop_back();
    }
    hits_.push_back(hit);
    std::push_heap(hits_.begin(), hits_.end(), better_);
    return true;
  }
  std::vector<Hit> take() {
    std::sort_heap(hits_.begin(), hits_.end(), better_);
    return std::move(hits_);
  }

 private:
  struct Better {
    IdOf id_of;
    bool ignore_ids;
    bool operator()(const Hit& a, const Hit& b) const {
      if (a.score != b.score) return a.score > b.score;
      return !ignore_ids && std::string_view(id_of(a)) < std::string_view(id_of(b));
    }
  };
  const size_t k_;
  const Better better_;
  std::vector<Hit> hits_;  // a heap with the worst of the best rows in front
};

template <class Hit, class IdOf>
BestRows<Hit, IdOf> best_rows(uint32_t k, IdOf id_of, bool ignore_ids = false) {
  return {k, std::move(id_of), ignore_ids};
}

}  // namespace vw
