// The vectors under a code set or a graph, and the check of a search result.
#pragma once

#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

#include "base/check.h"
#include "fuzz_sections.h"
#include "index/index.h"

namespace vw::fuzz {

// The section "params". Any bytes give a legal case.
struct VectorCase {
  uint32_t count = 1;
  uint32_t dim = 1;
  index::Metric metric = index::Metric::kCosine;
  uint8_t style = 0;  // how the vectors look, see number()
  uint32_t k = 1;
  uint32_t effort = 10;
  uint32_t work_limit = 0;
  uint8_t only_every = 0;  // 0: all rows may be hits
  uint8_t query_row = 0;   // the query is close to this row

  static VectorCase read(ByteSpan bytes) {
    ByteReader in(bytes);
    VectorCase out;
    out.count = 1 + in.get<uint16_t>() % 300;
    out.dim = 1 + in.get<uint8_t>() % 40;
    out.metric = static_cast<index::Metric>(1 + in.get<uint8_t>() % 3);
    out.style = in.get<uint8_t>() % 5;
    out.k = in.get<uint16_t>() % 320;
    out.effort = in.get<uint16_t>();
    out.work_limit = in.get<uint16_t>();
    out.only_every = in.get<uint8_t>();
    out.query_row = in.get<uint8_t>();
    return out;
  }
  Bytes write() const {
    ByteWriter out;
    out.put(static_cast<uint16_t>(count - 1));
    out.put(static_cast<uint8_t>(dim - 1));
    out.put(static_cast<uint8_t>(static_cast<uint8_t>(metric) - 1));
    out.put(style);
    out.put(static_cast<uint16_t>(k));
    out.put(static_cast<uint16_t>(effort));
    out.put(static_cast<uint16_t>(work_limit));
    out.put(only_every);
    out.put(query_row);
    return out.take();
  }

  float number(uint32_t row, uint32_t column, std::minstd_rand& random) const {
    const auto noise = static_cast<float>(random() % 2001) / 1000.0F - 1.0F;
    switch (style) {
      case 1: return static_cast<float>((row / 4 * 31 + column) % 7) - 3.0F;  // four equal rows each
      case 2: return noise * 1e17F;                                          // near the longest length
      case 3: return noise * 1e-30F;                                         // squares are 0 in a float
      case 4: return 1.0F;                                                   // all rows are equal
      default: return noise;
    }
  }
};

struct Vectors {
  std::vector<float> numbers;
  index::VectorSet set;
  std::vector<float> query;
};

// `wanted` holds numbers for the first rows. A row that prepare_vector() refuses becomes (1, 1, ...).
inline Vectors make_vectors(const VectorCase& c, ByteSpan wanted = {}) {
  Vectors out;
  std::minstd_rand random(c.count * 41 + c.dim);
  ByteReader in(wanted);
  std::vector<float> row(c.dim);
  for (uint32_t i = 0; i <= c.count; ++i) {  // the row after the last one is the query
    for (uint32_t d = 0; d < c.dim; ++d) row[d] = in.remaining() >= 4 ? in.get<float>() : c.number(i, d, random);
    if (i == c.count && c.query_row % 2 == 0) {
      const auto near = out.numbers.begin() + static_cast<std::ptrdiff_t>(c.query_row % c.count) * c.dim;
      row.assign(near, near + c.dim);
    }
    auto prepared = index::prepare_vector(row, c.dim, c.metric);
    if (!prepared.ok()) prepared = index::prepare_vector(std::vector<float>(c.dim, 1.0F), c.dim, c.metric);
    if (i < c.count) out.numbers.insert(out.numbers.end(), prepared->begin(), prepared->end());
    if (i == c.count) out.query = std::move(prepared).value();
  }
  out.set = {out.numbers.data(), c.count, c.dim, c.metric};
  return out;
}

inline Bitmap allowed_rows(const VectorCase& c) {
  Bitmap rows(c.count);
  for (uint32_t row = 0; row < c.count; ++row) {
    if (c.only_every == 0 || row % c.only_every == 0) rows.set(row);
  }
  return rows;
}

// Whatever codes and graph say: the hits are allowed rows, each once, best first, and each score is
// the one of the full vectors. A graph compares the rows of a node once. A hostile graph can put
// different rows into a node, and then a score is only the score of some row.
inline void check_hits(const index::SearchResult& found, const Vectors& vectors, const index::SearchOptions& options,
                       bool rows_share_nodes = false) {
  index::SearchOptions everything;
  everything.k = vectors.set.count;
  const auto exact = index::scan(vectors.set, nullptr, vectors.query, everything);
  VW_CHECK(exact.ok() && exact->hits.size() == vectors.set.count);
  std::vector<float> scores(vectors.set.count);
  for (const index::Hit& hit : exact->hits) scores[hit.slot] = hit.score;
  VW_CHECK(std::ranges::all_of(scores, [](float score) { return std::isfinite(score); }));

  VW_CHECK(found.hits.size() <= options.k);
  Bitmap seen(vectors.set.count);
  for (size_t i = 0; i < found.hits.size(); ++i) {
    const index::Hit& hit = found.hits[i];
    VW_CHECK(hit.slot < vectors.set.count && !seen.test(hit.slot));
    seen.set(hit.slot);
    VW_CHECK(options.allowed == nullptr || options.allowed->test(hit.slot));
    VW_CHECK(hit.score == scores[hit.slot] || (rows_share_nodes && std::ranges::find(scores, hit.score) != scores.end()));
    if (i == 0) continue;
    const index::Hit& before = found.hits[i - 1];
    VW_CHECK(before.score > hit.score || (before.score == hit.score && before.slot < hit.slot));
  }
}

}  // namespace vw::fuzz
