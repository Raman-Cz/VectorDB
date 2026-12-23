// The one small file that says what the database consists of. It has at most kMaxManifestSize bytes.
// Promise: publish() replaces the manifest in one step. After a crash the folder holds the old
// one or the new one, complete. A damaged manifest is an error and never "an empty database".
// Design: docs/DESIGN.md sections 6 and 7. The stored form is the table at the top of manifest.cpp.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/status.h"
#include "fs/fs.h"
#include "store/container.h"
#include "store/schema.h"

namespace vw::store {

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

// Rules that hold for every manifest. A broken one is kInvalidArgument.
// - Each schema passes check_schema. Collection numbers and names are unique, and the numbers are
//   below next_collection.
// - File numbers (segments, graphs, oldest log) are above 0, unique and below next_file_number.
// - A segment belongs to a known collection. Its marks rise and are below its row count. Without
//   marks, oldest_mark_ms is 0.
// - A graph belongs to a vector field of the schema, or to a field number that was given out once
//   and is not in the schema any more. A drop changes only the schema: the segment keeps the graph
//   of the dropped field until a merge rewrites it, and the manifest must be valid until then.
// - first_group is above 0 and at most durable_group + 1, because a log is synced before the next
//   one starts.
// - purge_completed <= purge_started <= flushed_seq.
// - No number is above 2^62, so there always is a next one.
Status check_manifest(const Manifest& manifest);

// kNotFound if there is no manifest, kDamaged if it fails any check, also if it is empty or cut.
// kIoError if a read failed. A left-over MANIFEST.tmp is ignored.
// Memory: a mark takes at least 1 bit in the file and 4 bytes in SegmentEntry::marks. So 64 MiB hold
// at most 536,870,912 marks, and they take at most 2 GiB. Only a hostile file comes near to that.
Result<Manifest> read_manifest(Fs& fs, const std::string& folder);

// Writes MANIFEST.tmp, syncs it, renames it to MANIFEST, syncs the folder. Every file that the
// manifest names must already be safe.
// Error kResourceExhausted: the disk was full while MANIFEST.tmp was written. The old manifest still
// counts, and the caller may go on and try again later. The function removes MANIFEST.tmp. A full
// disk can refuse that too, but a left-over file does no harm: the next publish removes it first.
// Error kTooLarge: the manifest needs more than kMaxManifestSize. The rest is as for a full disk.
// Error kInvalidArgument: the manifest breaks a rule of check_manifest. The disk was not touched.
// Any other error: the state on disk is unknown. The caller stops writing and deletes nothing.
Status publish_manifest(Fs& fs, const std::string& folder, const Manifest& manifest);

}  // namespace vw::store
