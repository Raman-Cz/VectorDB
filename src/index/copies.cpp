#include "index/copies.h"

#include <algorithm>
#include <bit>
#include <numeric>

#include "base/plant.h"

namespace vw::index {
namespace {

constexpr uint64_t kPiece = 1024;  // rows between two looks at `cancel`

// Adding zero turns -0 into 0.
uint32_t bits(float x) { return std::bit_cast<uint32_t>(x + 0.0F); }

uint64_t hash_of(const float* row, uint32_t dim) {
  uint64_t h = dim;
  for (uint32_t i = 0; i < dim; ++i) h = std::rotl((h ^ bits(row[i])) * 0x9E3779B97F4A7C15U, 29);
  return h;
}

// Below 0, 0 or above 0. The order of the bits is a complete order, also for damaged numbers.
int compare(const float* a, const float* b, uint32_t dim) {
  for (uint32_t i = 0; i < dim; ++i) {
    if (bits(a[i]) != bits(b[i])) return bits(a[i]) < bits(b[i]) ? -1 : 1;
  }
  return 0;
}

// A merge sort in steps, because one std::sort of long equal vectors can take seconds and nobody
// could cancel it. False: cancelled, and the order is not complete.
template <class Before>
bool sort_in_steps(std::vector<uint32_t>& items, ThreadPool& pool, const std::atomic<bool>* cancel, Before before) {
  const uint64_t count = items.size();
  const auto at = [](std::vector<uint32_t>& list, uint64_t i) { return list.begin() + static_cast<std::ptrdiff_t>(i); };
  pool.parallel_for(count, kPiece, [&](uint64_t begin, uint64_t end) {
    if (!is_cancelled(cancel)) std::sort(at(items, begin), at(items, end), before);
  });
  std::vector<uint32_t> merged(count);
  for (uint64_t width = kPiece; width < count; width *= 2) {
    pool.parallel_for((count - 1) / (2 * width) + 1, 1, [&](uint64_t pair, uint64_t) {
      if (is_cancelled(cancel)) return;
      VW_PROBE("index.copies_merge_step");
      const uint64_t low = pair * 2 * width;
      const uint64_t middle = std::min(low + width, count);
      const uint64_t high = std::min(low + 2 * width, count);
      std::merge(at(items, low), at(items, middle), at(items, middle), at(items, high), at(merged, low), before);
    });
    items.swap(merged);
  }
  return !is_cancelled(cancel);
}

// Writes the lowest row with the same vector for each row. False: cancelled.
bool find_first_rows(const VectorSet& vectors, ThreadPool& pool, const std::atomic<bool>* cancel,
                     std::vector<uint32_t>& first) {
  std::vector<uint64_t> hashes(vectors.count);
  pool.parallel_for(vectors.count, kPiece, [&](uint64_t begin, uint64_t end) {
    for (uint64_t slot = begin; slot < end && !is_cancelled(cancel); ++slot) {
      hashes[slot] = hash_of(vectors.at(static_cast<uint32_t>(slot)), vectors.dim);
    }
  });
  // Sorting by hash and then by the numbers keeps the work bounded even if someone picks many
  // different vectors with one hash.
  std::vector<uint32_t> order(vectors.count);
  std::iota(order.begin(), order.end(), 0U);
  const bool sorted = sort_in_steps(order, pool, cancel, [&](uint32_t a, uint32_t b) {
    if (hashes[a] != hashes[b]) return hashes[a] < hashes[b];
    const int difference = compare(vectors.at(a), vectors.at(b), vectors.dim);
    return difference != 0 ? difference < 0 : a < b;
  });
  if (!sorted) return false;

  const bool by_hash_only = VW_PLANT("index.equal_hash_is_enough");
  first.resize(vectors.count);
  for (uint32_t i = 0; i < vectors.count; ++i) {
    if (i % kPiece == 0 && is_cancelled(cancel)) return false;
    const bool copy = i > 0 && hashes[order[i]] == hashes[order[i - 1]] &&
                      (by_hash_only || compare(vectors.at(order[i]), vectors.at(order[i - 1]), vectors.dim) == 0);
    first[order[i]] = copy ? first[order[i - 1]] : order[i];
  }
  return true;
}

}  // namespace

bool group_copies(const VectorSet& vectors, ThreadPool& pool, const std::atomic<bool>* cancel, GraphData& data) {
  data.nodes = vectors.count;
  if (VW_PLANT("index.copies_not_merged")) return true;
  std::vector<uint32_t> first;
  if (!find_first_rows(vectors, pool, cancel, first)) return false;
  std::vector<uint32_t> node_of(vectors.count);  // only the entries of first rows are used
  uint32_t different = 0;
  for (uint32_t slot = 0; slot < vectors.count; ++slot) {
    if (first[slot] == slot) node_of[slot] = different++;
  }
  if (different == vectors.count) return true;  // node n is row n

  data.nodes = different;
  data.row_at.assign(static_cast<size_t>(different) + 1, 0);
  data.rows.resize(vectors.count);
  for (uint32_t slot = 0; slot < vectors.count; ++slot) ++data.row_at[node_of[first[slot]] + 1];
  std::partial_sum(data.row_at.begin(), data.row_at.end(), data.row_at.begin());
  std::vector<uint32_t> at(data.row_at.begin(), data.row_at.end() - 1);
  for (uint32_t slot = 0; slot < vectors.count; ++slot) data.rows[at[node_of[first[slot]]]++] = slot;
  return true;
}

}  // namespace vw::index
