// What a damaged folder still holds, before any row is read.
// Promise: find_source() looks at every file that can hold rows. It says which files count, and in
// which order. It writes nothing. A damaged file adds a line to the report and is no error.
// Design: docs/DESIGN.md section 12.
//
// The order is the time. If the same id comes twice, the later one is newer:
// - A segment holds each of its rows as it was at the newest request of the segment (`origin` in
//   segment_sections.h). So the segment comes after every request up to this one.
// - With a manifest, the marks say which rows of a segment are deleted. All segments come first, and
//   then the requests that no segment holds.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "engine/request.h"
#include "engine/salvage_report.h"
#include "fs/fs.h"
#include "store/manifest.h"
#include "wal/remains.h"

namespace vw {

struct SegmentSource {
  uint64_t number = 0;
  uint64_t collection = 0;
  uint64_t newest_seq = 0;             // 0 with a manifest: it comes before every request
  std::optional<uint32_t> row_count;   // these two come from the manifest
  std::vector<uint32_t> marks;         // deleted rows, in rising order
};
struct LogSource {
  uint64_t number = 0;
  // From the manifest, or from the header of the log itself, or from the header of another log.
  // Nothing if no secret is left. Then no group can be proven.
  std::optional<wal::Identity> identity;
};
struct GroupSource {
  uint64_t log = 0;  // file number
  wal::FoundGroup group;
  uint64_t last_seq() const { return group.header.first_seq + group.header.count - 1; }
};

struct SalvageSource {
  store::Id16 database_id{};
  uint64_t flushed_seq = 0;             // the segments hold the requests up to it; 0 without a manifest
  std::vector<SegmentSource> segments;  // in the order of time
  std::map<uint64_t, wal::Identity> logs;  // by file number, only those with a known secret
  std::vector<GroupSource> groups;      // in the order of time, only those with newer requests
  std::map<uint64_t, store::Schema> collections;  // the last known schemas, by number
  std::map<uint64_t, std::string> dropped;  // collections that are left out on purpose, with their names
};

Result<SalvageSource> find_source(Fs& fs, const std::string& folder, Problems& problems);

// The requests of one group. An error adds a line to the report, and the answer is empty.
std::vector<Request> read_group_requests(Fs& fs, const std::string& folder, const wal::Identity& identity,
                                         const GroupSource& source, Problems& problems);

// The part of find_source() that reads the logs: which groups count, and what is lost between them.
// `manifest` is null if there is none.
std::vector<GroupSource> find_groups(Fs& fs, const std::string& folder, std::vector<LogSource> logs,
                                     const store::Manifest* manifest, Problems& problems);

}  // namespace vw
