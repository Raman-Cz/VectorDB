// Vector search inside one segment: exact scan and graph.
// Promise: scan() returns the true best rows. search_graph() can miss rows, and says how much
// work it did. Both check at the entry that query, codes, filter and graph fit the vectors, so a
// wrong size is an error and never a read outside an array.
// Nothing here touches the disk. Everything is safe for many readers at once.
// Design: docs/DESIGN.md section 9, docs/DECISIONS.md D14, D17, D18.
//
// Rows that lack a vector are not in here: the caller maps rows to slots 0..count-1.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "base/bitmap.h"
#include "base/bytes.h"
#include "base/status.h"
#include "base/thread_pool.h"

namespace vw::index {

enum class Metric : uint8_t { kCosine = 1, kDot = 2, kL2 = 3 };

// Vectors in one block of memory, one after the other. For kCosine they are unit vectors.
// The owner keeps the memory alive.
struct VectorSet {
  const float* data = nullptr;
  uint32_t count = 0;
  uint32_t dim = 0;
  Metric metric = Metric::kCosine;
  const float* at(uint32_t slot) const { return data + static_cast<size_t>(slot) * dim; }
};

// Checks and prepares a vector from a user: exactly `dim` finite numbers, the length rules of
// DESIGN.md section 3, and unit length for kCosine (computed in 64-bit). A vector that was prepared
// before comes back without any change.
Result<std::vector<float>> prepare_vector(std::span<const float> input, uint32_t dim, Metric metric);

// Checks stored vectors, which a damaged file can change: finite numbers, the length rules, and unit
// length for kCosine. Every vector from prepare_vector passes. kDamaged names the first wrong row.
// One damaged row spoils the codes of its whole segment, so call this when a segment is opened.
Status check_vectors(const VectorSet& vectors);

// Higher is better: cosine (-1 to 1), dot product, or minus the distance (not squared).
struct Hit {
  uint32_t slot;
  float score;
};

struct SearchOptions {
  uint32_t k = 10;
  // Only these slots may be returned. Null means all. Its size must be the row count.
  const Bitmap* allowed = nullptr;
  // Orders two slots with equal scores (the caller compares ids). Empty means by slot number.
  std::function<bool(uint32_t, uint32_t)> tie_before;
  // Asked after about every 1,000 rows. True means: stop and return what you have.
  std::function<bool()> should_stop;
};

struct SearchResult {
  std::vector<Hit> hits;      // best first, at most k
  bool stopped = false;       // should_stop ended the work
  bool gave_up = false;       // the graph passed its work limit; the caller must scan
  uint64_t visited = 0;       // rows compared by code, the extra starts of a graph included
  uint64_t full_checks = 0;   // rows compared with full vectors
};

// 8-bit codes with one scale and one error length for each row, after subtracting the mean.
class CodeSet {
 public:
  // `vectors` comes from the engine itself, so a wrong shape stops the process (VW_CHECK).
  static CodeSet build(const VectorSet& vectors, ThreadPool& pool);
  void write(ByteWriter& out) const;
  // Checks every size, and that scales and errors are finite and not negative.
  static Result<CodeSet> read(ByteSpan bytes, uint32_t count, uint32_t dim, Metric metric);
  uint64_t memory_bytes() const;
  // CRC32C of all numbers. A graph stores it, so that it is never used with other codes.
  uint32_t checksum() const;

  // The members are open to the code in src/index only; other modules treat CodeSet as closed.
  uint32_t count = 0;
  uint32_t dim = 0;
  Metric metric = Metric::kCosine;
  std::vector<float> mean;      // dim numbers
  std::vector<int8_t> codes;    // count * dim numbers
  std::vector<float> scales;    // x - mean is about scale * code
  std::vector<float> errors;    // at least |x - mean - scale * code|, rounded up
  std::vector<float> lengths;   // |scale * code|, rounded up
  float unit_error = 0;         // kCosine: the largest difference of |x|^2 from 1, rounded up
};

// Exact. `codes` may be null (memtable, small sets): then every row is compared in full.
// `query` must come from prepare_vector. kInvalidArgument if the query, the codes or the filter do
// not have the size, dimension and metric of `vectors`.
Result<SearchResult> scan(const VectorSet& vectors, const CodeSet* codes, std::span<const float> query,
                          const SearchOptions& options);

struct GraphParams {
  uint32_t links = 16;             // M: links per node and level; level 0 has twice as many
  uint32_t build_effort = 200;     // ef_construction
  uint64_t seed = 1;
  uint32_t check_queries = 200;    // stored rows used to check the finished graph, at least 1
  float min_recall = 0.95F;        // recall@10 at effort 100, 0 to 1; below it the graph is not trusted
};

// If trusted(), a caller can rely on this: every row is found by its own vector at effort 100 or
// more, without a filter. "Found" means that a hit has the score of the row or a better one.
// The build searches each row to make sure. A row that it loses can become an extra start: every
// search also begins there. The build repeats this until it loses no row.
class Graph {
 public:
  ~Graph();
  Graph(Graph&&) noexcept;
  Graph& operator=(Graph&&) noexcept;

  // Equal vectors share one node. For kDot the longest vectors are added first, with one extra
  // number kept outside the codes. `cancel` stops the build with kResourceExhausted and the message
  // "cancelled". kInvalidArgument if codes and vectors do not match, or a parameter is outside its
  // range.
  static Result<Graph> build(const VectorSet& vectors, const CodeSet& codes, const GraphParams& params,
                             ThreadPool& pool, const std::atomic<bool>* cancel = nullptr);
  void write(ByteWriter& out) const;
  // Checks every number, so that a search can never leave its arrays, that the graph was built
  // with exactly these codes, and that a complete walk meets every node. Otherwise kDamaged.
  static Result<Graph> read(ByteSpan bytes, const CodeSet& codes);

  // The build lost no row, the recall of its check reached min_recall, and at most one node in 20 is
  // an extra start. Use the graph only then. The check asks stored rows, and queries of another kind
  // can do worse.
  bool trusted() const;
  float checked_recall() const;  // the measured value, without counting the asked row itself
  uint32_t nodes() const;
  uint32_t extra_starts() const;
  uint64_t memory_bytes() const;

 private:
  friend Result<SearchResult> search_graph(const Graph&, const VectorSet&, const CodeSet&,
                                           std::span<const float>, uint32_t, uint64_t, const SearchOptions&);
  struct Data;
  explicit Graph(std::unique_ptr<Data> data);
  std::unique_ptr<Data> data_;
};

// Walks by code, then ranks every candidate with full vectors. With `allowed`, the list of
// allowed rows decides when to stop. If more than `work_limit` rows would have to be compared by
// code, it gives up and returns no hits.
// kInvalidArgument as for scan, and if the graph was built for another row count, dimension or
// metric than those of `vectors`.
Result<SearchResult> search_graph(const Graph& graph, const VectorSet& vectors, const CodeSet& codes,
                                  std::span<const float> query, uint32_t effort, uint64_t work_limit,
                                  const SearchOptions& options);

}  // namespace vw::index
