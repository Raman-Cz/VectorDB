// What goes into the engine and what comes out. The meaning of each part is in docs/API.md.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "filter/filter.h"
#include "index/index.h"

namespace vw {

enum class Durability { kDisk, kOs };

// An open refuses a budget below kSmallestBudget, and a 0 in flush_bytes, log_flush_bytes or
// max_segment_rows. A budget below flush_bytes works: a flush also starts when the memory is short.
inline constexpr uint64_t kSmallestBudget = 64 << 10;
struct Options {
  uint64_t memory_budget = uint64_t{4} << 30;
  uint64_t flush_bytes = uint64_t{64} << 20;       // size of a full memtable
  uint64_t log_flush_bytes = uint64_t{256} << 20;  // a longer log also starts a flush
  uint64_t purge_age_ms = uint64_t{7} * 24 * 3600 * 1000;
  uint32_t graph_min_rows = 100'000;
  uint32_t max_segment_rows = 1'000'000;
  uint64_t max_segment_bytes = uint64_t{1} << 30;
  uint64_t min_free_disk = uint64_t{256} << 20;    // below it, writes are refused before the log
  uint64_t min_free_for_deletes = uint64_t{32} << 20;
  unsigned workers = 3;              // threads that help with graph builds
  std::string lock_note;             // shown to a process that finds the folder locked
  // Test mode: no threads. A write runs on the calling thread, and background work runs only
  // when the test calls run_step(). One seed then gives one run.
  bool manual = false;
};

struct VectorFieldSpec {
  std::string name;
  uint32_t dim = 0;
  index::Metric metric = index::Metric::kCosine;
  std::string model;
};
struct IndexedFieldSpec {
  std::string name;
  filter::FieldType type = filter::FieldType::kString;
};
struct CollectionSpec {
  std::string name;
  std::vector<VectorFieldSpec> vectors;
  std::string default_vector;  // may be empty when there is one vector field or none
  std::vector<std::string> texts;
  std::vector<IndexedFieldSpec> fields;
};

// Exactly one member is set.
struct SchemaChange {
  std::optional<VectorFieldSpec> add_vector;
  std::optional<std::string> drop_vector;
  std::optional<std::string> default_vector;
  bool force = false;  // for default_vector: switch although rows lack the new vector
  std::optional<std::string> add_text;
  std::optional<IndexedFieldSpec> add_field;
};

struct Row {
  std::string id;
  std::map<std::string, std::vector<float>> vectors;
  std::map<std::string, std::string> texts;
  filter::Object metadata;
};
// For set(): a named part changes, an empty optional removes it, the rest stays.
struct RowChange {
  std::string id;
  std::map<std::string, std::optional<std::vector<float>>> vectors;
  std::map<std::string, std::optional<std::string>> texts;
  std::map<std::string, std::optional<filter::Value>> metadata;
};

struct WriteResult {
  uint64_t seq = 0;
  uint64_t epoch = 0;
  Durability durability = Durability::kDisk;  // the level that was reached
  uint64_t inserted = 0;
  uint64_t replaced = 0;
  uint64_t changed = 0;
  uint64_t deleted = 0;
  std::vector<std::string> missing;  // for set(): ids that do not exist
};

struct Include {
  bool vectors = false;
  bool texts = false;
  bool metadata = false;
};

// Takes the rows of a long answer one by one, so that nobody must hold all of them. False means that
// the caller has enough. Then the engine reads no further row.
using TakeRow = std::function<bool(Row)>;

struct GetResult {
  std::vector<Row> rows;  // in the order of the request; empty if a TakeRow got them
  std::vector<std::string> missing;
  uint64_t seq = 0;
};

struct ListRequest {
  std::optional<filter::Filter> filter;
  std::string missing_vector;  // only rows without this vector field; empty: all rows
  uint32_t limit = 100;
  std::string after;           // the last id of the page before
  Include include;
};
struct ListResult {
  std::vector<Row> rows;  // in id order (bytes); empty if a TakeRow got them
  std::optional<std::string> next;
  uint64_t total = 0;     // all rows that match, over all pages
  std::vector<std::string> unknown_fields;  // names in the filter that no schema declares and no row has
  uint64_t seq = 0;
};

struct SearchRequest {
  std::optional<std::vector<float>> vector;
  std::string vector_field;  // empty: the default field
  std::optional<std::string> text;
  std::vector<std::string> text_fields;  // empty: all text fields
  uint32_t k = 10;
  std::optional<filter::Filter> filter;
  bool exact = false;
  uint32_t effort = 100;
  uint32_t time_limit_ms = 0;  // 0: none
  Include include;
};
struct SearchHit {
  Row row;  // always the id; the rest as asked
  float score = 0;
  std::optional<float> vector_score;
  std::optional<float> text_score;
};
using TakeHit = std::function<bool(SearchHit)>;  // like TakeRow
enum class Method { kScan, kGraph, kMixed };
struct SearchResponse {
  std::vector<SearchHit> hits;  // empty if a TakeHit got them
  uint64_t expected = 0;
  bool exact = true;
  Method method = Method::kScan;
  bool stopped_early = false;
  uint64_t rows_without_vector = 0;
  std::vector<std::string> unknown_fields;
  uint64_t seq = 0;
};

struct RecoveryReport {
  // The last run ended with a close, and nothing is missing since then. False after a crash, and also
  // if the end of the log was cut off later. Then nobody can tell the two apart: every request since
  // the last flush, merge, graph or purge can be missing, also a confirmed one.
  bool clean_end = false;
  uint64_t replayed_requests = 0;
  std::string dropped_file;  // empty: nothing was dropped
  uint64_t dropped_at = 0;
  uint64_t dropped_bytes = 0;
  uint64_t removed_orphans = 0;
  uint64_t damaged_graphs = 0;  // they are built again
};

struct CollectionStats {
  CollectionSpec spec;
  uint64_t rows = 0;          // visible rows
  uint64_t deleted_rows = 0;  // marked in sealed segments, not purged yet
  uint64_t segments = 0;
  uint64_t graphs = 0;
  uint64_t untrusted_graphs = 0;
  std::map<std::string, uint64_t> rows_with_vector;
};
struct Stats {
  // Not ok: the database is closed, this process is a fork of the owner, or there was no memory. Then
  // the collections and the numbers below are empty and mean nothing.
  Status error = {};
  bool read_only = false;  // also after a close
  std::string read_only_reason;
  uint64_t seq = 0;
  uint64_t durable_seq = 0;
  uint64_t flushed_seq = 0;
  uint64_t purged_seq = 0;
  uint64_t epoch = 0;
  uint64_t memory_used = 0;  // can be above the budget: a flush and a purge never wait for memory
  uint64_t memory_budget = 0;
  uint64_t waiting_memtables = 0;
  std::string job_error;  // of the last merge, graph build or purge step; empty if it worked
  // The newest purge. 0: nobody has asked for one since the open. It is done if purged_seq has reached
  // it. purge_error is what holds it up. A success of other work does not clear it.
  uint64_t purge_target = 0;
  std::string purge_error;
  // Old files that wait for their removal: a search with an old snapshot or a backup still reads
  // them, or the disk refused it. They can hold deleted rows.
  uint64_t old_files = 0;
  RecoveryReport recovery;
  std::map<std::string, CollectionStats> collections;
};

// Pieces of background work, for manual mode. A test can order them in any way.
enum class Step {
  kFlushBuild,    // a worker writes the segments of the oldest sealed memtable
  kFlushPublish,  // the committer publishes them
  kMergeBuild,    // a worker writes a merged or rewritten segment, or a graph, or a purge part
  kMergePublish,  // the committer publishes it, or goes on with a purge, or removes old files
  kLogSync,       // the timed sync after `os` writes
  kSeal,          // the seal after a quiet time
};

}  // namespace vw
