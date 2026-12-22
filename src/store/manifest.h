// The one small file that says what the database consists of.
// Promise: publish() replaces the manifest in one step. After a crash the folder holds the old
// one or the new one, complete. A damaged manifest is an error and never "an empty database".
// Design: docs/DESIGN.md sections 6 and 7.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/status.h"
#include "fs/fs.h"
#include "store/container.h"

namespace vw::store {

// The schema types are plain numbers here. The engine gives them their meaning and checks them.
struct VectorField {
  uint32_t id = 0;  // never reused inside a collection
  std::string name;
  uint32_t dim = 0;
  uint8_t metric = 0;
  std::string model;
  friend bool operator==(const VectorField&, const VectorField&) = default;
};
struct TextField {
  uint32_t id = 0;
  std::string name;
  friend bool operator==(const TextField&, const TextField&) = default;
};
struct IndexedField {
  uint32_t id = 0;
  std::string name;
  uint8_t type = 0;
  friend bool operator==(const IndexedField&, const IndexedField&) = default;
};
struct Schema {
  uint64_t collection = 0;  // never reused inside a database
  std::string name;
  uint64_t version = 0;     // the seq of its last change
  uint32_t next_field_id = 1;
  uint32_t default_vector = 0;  // field id; 0 means none
  std::vector<VectorField> vectors;
  std::vector<TextField> texts;
  std::vector<IndexedField> fields;
  friend bool operator==(const Schema&, const Schema&) = default;
};

struct SegmentEntry {
  uint64_t number = 0;
  uint64_t collection = 0;
  uint32_t row_count = 0;
  uint64_t bytes = 0;
  std::map<uint32_t, uint64_t> graphs;  // vector field id -> file number
  std::vector<uint32_t> marks;          // deleted rows, in rising order
  uint64_t oldest_mark_ms = 0;          // wall clock; 0 without marks
  friend bool operator==(const SegmentEntry&, const SegmentEntry&) = default;
};

struct Manifest {
  Id16 database_id{};
  Id16 secret{};
  uint64_t generation = 0;
  uint64_t epoch = 0;
  uint64_t next_file_number = 1;
  uint64_t next_collection = 1;   // as it was at flushed_seq
  uint64_t flushed_seq = 0;
  uint64_t oldest_log = 0;        // file number; 0 only before the first log exists
  uint64_t first_group = 1;       // the first group number of that log
  uint64_t durable_group = 0;     // the highest group that was synced when this was written
  uint64_t purge_started = 0;     // seq
  uint64_t purge_completed = 0;   // seq
  std::vector<Schema> schemas;    // as they were at flushed_seq
  std::vector<SegmentEntry> segments;
  friend bool operator==(const Manifest&, const Manifest&) = default;
};

// Rules that hold for every manifest: unique numbers and names, marks inside their segment and
// in rising order, segments of known collections, numbers below next_file_number.
Status check_manifest(const Manifest& manifest);

// kNotFound if there is no manifest, kDamaged if it fails any check.
Result<Manifest> read_manifest(Fs& fs, const std::string& folder);

// Writes MANIFEST.tmp, syncs it, renames it to MANIFEST, syncs the folder. Every file that the
// manifest names must already be safe.
// Error kResourceExhausted: the disk was full while MANIFEST.tmp was written. The function removed
// it, the old manifest still counts, and the caller may go on and try again later.
// Any other error: the state on disk is unknown. The caller stops writing and deletes nothing.
Status publish_manifest(Fs& fs, const std::string& folder, const Manifest& manifest);

}  // namespace vw::store
