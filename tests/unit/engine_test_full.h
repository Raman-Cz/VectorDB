// A small database with one of everything that a folder can hold. For the tests of check, backup
// and salvage.
#pragma once

#include <algorithm>

#include "engine/segment.h"
#include "engine_test_machine.h"
#include "store/manifest.h"
#include "wal/scan.h"
#include "wal/wal.h"

namespace vw::test {

// Merges build the graphs, and they are not here yet. So a test adds one by hand, to the largest
// segment. The database is closed before and open afterwards.
inline void add_graph(Machine& m) {
  REQUIRE_OK(m.db->close());
  store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  store::SegmentEntry& entry = *std::ranges::max_element(manifest.segments, {}, &store::SegmentEntry::row_count);
  const store::Schema& schema = *std::ranges::find(manifest.schemas, entry.collection, &store::Schema::collection);
  const auto segment = must(Segment::open(m.fs, "db", manifest.database_id, entry, schema, HashKey{}));
  const uint32_t field = schema.vectors.at(0).id;
  ThreadPool pool(0);
  const Bytes graph = must(segment->build_graph(field, pool, nullptr));
  const uint64_t number = manifest.next_file_number++;
  must(write_graph_file(m.fs, "db", manifest.database_id, number, graph));
  entry.graphs[field] = number;
  ++manifest.generation;
  REQUIRE_OK(store::publish_manifest(m.fs, "db", manifest));
  REQUIRE_OK(m.open());
}

// Two segments, a mark in one of them, a graph, and several live logs. Memtables wait for their
// flush. One more put is possible before the next flush.
struct FullMachine : DocsMachine {
  explicit FullMachine(int rows = 300, uint64_t seed = 1) : DocsMachine(seed) {
    std::vector<Row> many;
    for (int i = 0; i < rows; ++i) many.push_back(numbered_row("r" + std::to_string(i), i));
    must(db->put("docs", many));
    must(db->flush());
    options.flush_bytes = 1;  // from here on, each put fills a memtable
    add_graph(*this);
    put("a", 1);
    must(db->flush());
    remove("r3");
    must(db->flush());
    remove("a");
    put("b", 2);
    put("c", 3);
  }
};

}  // namespace vw::test
