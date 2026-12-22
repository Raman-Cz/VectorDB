// A graph as bytes. The reader trusts nothing: checksums find accidents, but whoever changes a file
// on purpose can write them again. After read() every number in the graph is inside its array.
#include <algorithm>
#include <cmath>
#include <string>

#include "base/plant.h"
#include "index/byte_arrays.h"
#include "index/graph_data.h"
#include "index/reach.h"

namespace vw::index {
namespace {

constexpr uint8_t kVersion = 1;

bool rising_below(const std::vector<uint32_t>& numbers, uint32_t limit) {
  const bool rising = std::adjacent_find(numbers.begin(), numbers.end(), std::greater_equal<>()) == numbers.end();
  return rising && (numbers.empty() || numbers.back() < limit);
}

// Every row belongs to exactly one node, and every node has a row.
bool rows_ok(const GraphData& data) {
  if (data.row_at.front() != 0 || !rising_below(data.row_at, data.count + 1) || data.row_at.back() != data.count) {
    return false;
  }
  Bitmap seen(data.count);
  for (const uint32_t row : data.rows) {
    if (row >= data.count || seen.test(row)) return false;
    seen.set(row);
  }
  return true;
}

// One list of neighbours: the count fits, each neighbour exists on this level, the rest is zero.
bool links_ok(const GraphData& data, uint32_t node, uint32_t level) {
  const size_t size = data.block_size(level);
  const uint32_t* block = (level == 0 ? data.ground : data.upper).data() + data.block_at(node, level);
  if (block[0] >= size) return false;
  for (size_t i = 1; i <= block[0]; ++i) {
    if (block[i] >= data.nodes || data.levels[block[i]] < level) return false;
  }
  return std::all_of(block + 1 + block[0], block + size, [](uint32_t unused) { return unused == 0; });
}

bool all_links_ok(const GraphData& data) {
  if (VW_PLANT("index.neighbour_not_checked")) return true;
  for (uint32_t node = 0; node < data.nodes; ++node) {
    for (uint32_t level = 0; level <= data.levels[node]; ++level) {
      if (!links_ok(data, node, level)) return false;
    }
  }
  return true;
}

// No search may miss a part of the graph, so the starts must reach every node.
bool starts_ok(const GraphData& data) {
  if (!rising_below(data.starts, data.nodes)) return false;
  if (data.nodes == 0) return true;
  Reach reach(data);
  reach.add(data.entry);
  for (const uint32_t node : data.starts) reach.add(node);
  return reach.complete();
}

bool is_share(float x) { return x >= 0 && x <= 1; }  // false for NaN

// The numbers at the start decide how large the arrays are. trusted() is not stored. It follows from
// the recall, the lost nodes and the number of starts, so no file can say something that disagrees.
Status read_header(ByteReader& in, const CodeSet& codes, GraphData& data) {
  const uint8_t version = in.get<uint8_t>();
  if (in.ok() && version != kVersion) return damaged("graph: unknown version " + std::to_string(version));
  const uint8_t metric = in.get<uint8_t>();
  data.metric = codes.metric;
  data.dim = in.get<uint32_t>();
  data.count = in.get<uint32_t>();
  data.codes_checksum = in.get<uint32_t>();
  data.recall = in.get<float>();
  data.min_recall = in.get<float>();
  data.lost = in.get<uint32_t>();
  data.nodes = in.get<uint32_t>();
  data.links = in.get<uint32_t>();
  data.entry = in.get<uint32_t>();
  if (!in.ok()) return damaged("graph: too short");
  if (metric != static_cast<uint8_t>(codes.metric) || data.dim != codes.dim || data.count != codes.count) {
    return damaged("graph: metric, row count or dimension does not match the segment");
  }
  if (data.codes_checksum != codes.checksum() && !VW_PLANT("index.graph_of_other_codes")) {
    return damaged("graph: it was built with other codes");
  }
  if (!is_share(data.recall) || !is_share(data.min_recall) || data.lost > data.nodes) {
    return damaged("graph: wrong quality numbers");
  }
  const bool nodes_ok = data.nodes <= data.count && (data.nodes == 0) == (data.count == 0);
  const bool entry_ok = data.nodes == 0 ? data.entry == 0 : data.entry < data.nodes;
  if (!nodes_ok || !entry_ok || data.links < 2 || data.links > kMaxLinks) return damaged("graph: wrong header");
  return {};
}

}  // namespace

void Graph::write(ByteWriter& out) const {
  const GraphData& data = *data_;
  out.put(kVersion);
  out.put(static_cast<uint8_t>(data.metric));
  out.put(data.dim);
  out.put(data.count);
  out.put(data.codes_checksum);
  out.put(data.recall);
  out.put(data.min_recall);
  out.put(data.lost);
  out.put(data.nodes);
  out.put(data.links);
  out.put(data.entry);
  put_array<uint8_t>(out, data.levels);
  put_array<uint32_t>(out, data.ground);
  put_array<uint32_t>(out, data.upper);
  put_array<uint32_t>(out, data.row_at);
  put_array<uint32_t>(out, data.rows);
  out.put(static_cast<uint64_t>(data.starts.size()));
  put_array<uint32_t>(out, data.starts);
}

Result<Graph> Graph::read(ByteSpan bytes, const CodeSet& codes) {
  ByteReader in(bytes);
  auto data = std::make_unique<Data>();
  VW_TRY(read_header(in, codes, *data));
  data->levels = get_array<uint8_t>(in, data->nodes);
  if (!in.ok()) return damaged("graph: too short");
  const uint8_t top = data->nodes == 0 ? uint8_t{0} : data->levels[data->entry];
  if (top > kMaxLevel || std::any_of(data->levels.begin(), data->levels.end(), [&](uint8_t l) { return l > top; })) {
    return damaged("graph: a level is too high");
  }
  const uint64_t upper_blocks = data->place_upper_levels();
  if (upper_blocks > UINT32_MAX) return damaged("graph: too many levels");
  // At most 2^32 blocks of at most 257 numbers, so these products fit in 64 bits.
  data->ground = get_array<uint32_t>(in, static_cast<uint64_t>(data->nodes) * data->block_size(0));
  data->upper = get_array<uint32_t>(in, upper_blocks * data->block_size(1));
  if (data->nodes < data->count) {
    data->row_at = get_array<uint32_t>(in, static_cast<uint64_t>(data->nodes) + 1);
    data->rows = get_array<uint32_t>(in, data->count);
  }
  data->starts = get_array<uint32_t>(in, in.get_count(sizeof(uint32_t)));
  if (!in.at_end()) return damaged("graph: wrong size");
  if (!all_links_ok(*data)) return damaged("graph: a list of neighbours is wrong");
  if (data->nodes < data->count && !rows_ok(*data)) return damaged("graph: the lists of rows are wrong");
  if (!starts_ok(*data)) return damaged("graph: the extra starts are wrong");
  return Graph(std::move(data));
}

}  // namespace vw::index
