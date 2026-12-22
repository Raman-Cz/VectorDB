#include "index/copies.h"

#include <algorithm>
#include <bit>
#include <numeric>

#include "base/plant.h"

namespace vw::index {
namespace {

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

// Writes the lowest row with the same vector for each row. Returns how many vectors differ.
uint32_t find_first_rows(const VectorSet& vectors, ThreadPool& pool, std::vector<uint32_t>& first) {
  std::vector<uint64_t> hashes(vectors.count);
  pool.parallel_for(vectors.count, 1024, [&](uint64_t begin, uint64_t end) {
    for (uint64_t slot = begin; slot < end; ++slot) {
      hashes[slot] = hash_of(vectors.at(static_cast<uint32_t>(slot)), vectors.dim);
    }
  });
  // Sorting by hash and then by the numbers keeps the work bounded even if someone picks many
  // different vectors with one hash.
  std::vector<uint32_t> order(vectors.count);
  std::iota(order.begin(), order.end(), 0U);
  std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
    if (hashes[a] != hashes[b]) return hashes[a] < hashes[b];
    const int difference = compare(vectors.at(a), vectors.at(b), vectors.dim);
    return difference != 0 ? difference < 0 : a < b;
  });
  first.resize(vectors.count);
  uint32_t different = 0;
  for (uint32_t i = 0; i < vectors.count; ++i) {
    const bool copy = i > 0 && hashes[order[i]] == hashes[order[i - 1]] &&
                      compare(vectors.at(order[i]), vectors.at(order[i - 1]), vectors.dim) == 0;
    first[order[i]] = copy ? first[order[i - 1]] : order[i];
    if (!copy) ++different;
  }
  return different;
}

}  // namespace

void group_copies(const VectorSet& vectors, ThreadPool& pool, GraphData& data) {
  data.nodes = vectors.count;
  if (VW_PLANT("index.copies_not_merged")) return;
  std::vector<uint32_t> first;
  const uint32_t different = find_first_rows(vectors, pool, first);
  if (different == vectors.count) return;  // node n is row n

  data.nodes = different;
  data.row_at.assign(static_cast<size_t>(different) + 1, 0);
  data.rows.resize(vectors.count);
  std::vector<uint32_t> node_of(vectors.count);  // only the entries of first rows are used
  uint32_t next = 0;
  for (uint32_t slot = 0; slot < vectors.count; ++slot) {
    if (first[slot] == slot) node_of[slot] = next++;
    ++data.row_at[node_of[first[slot]] + 1];
  }
  std::partial_sum(data.row_at.begin(), data.row_at.end(), data.row_at.begin());
  std::vector<uint32_t> at(data.row_at.begin(), data.row_at.end() - 1);
  for (uint32_t slot = 0; slot < vectors.count; ++slot) data.rows[at[node_of[first[slot]]]++] = slot;
}

}  // namespace vw::index
