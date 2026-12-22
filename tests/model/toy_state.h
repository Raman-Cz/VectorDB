// The state of the toy engine, its stored form, and its searches.
// The code here is a second implementation of docs/API.md. It works in 32-bit numbers and in
// insertion order, unlike the model, so a slip in one of the two becomes visible.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/status.h"
#include "engine/types.h"
#include "fs/fs.h"

namespace vw::toy {

struct Collection {
  CollectionSpec spec;
  std::vector<Row> rows;  // in the order of their arrival; cosine vectors have length 1
  Row* find(const std::string& id);
};

struct State {
  uint64_t epoch = 0;
  uint64_t seq = 0;
  uint64_t purged_seq = 0;
  std::map<std::string, Collection> collections;
};

// One file with a checksum in front.
Bytes write_state(const State& state);
Result<State> read_state(ByteSpan bytes);

std::vector<float> prepare(const std::vector<float>& vector, index::Metric metric);
bool accepted_by(const filter::Filter& filter, const filter::Object& metadata);
Row copy_parts(const Row& row, const Include& include);
ListResult list(const Collection& collection, const ListRequest& request);
SearchResponse search(const Collection& collection, const SearchRequest& request, Clock& clock);

}  // namespace vw::toy
