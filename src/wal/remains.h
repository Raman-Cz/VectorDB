// What is left of a damaged log file. Only salvage uses this: a normal open refuses such a log.
// Promise: each group that this part returns has passed its checksum, and its proof if the secret
// is known. The time grows with the size of the file only, and nothing is ever written.
// Design: docs/DESIGN.md sections 5 and 12.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "wal/scan.h"
#include "wal/wal.h"

namespace vw::wal {

struct LogRemains {
  bool has_header = false;
  std::string header_problem;  // if there is no usable header
  uint64_t epoch = 0;          // these two come from the header
  uint64_t first_group = 0;
  uint64_t size = 0;           // of the file, but at most kMaxLogSize
  uint64_t used = 0;           // without the zeros at the end
  // By position. No group starts inside another one: without the secret, a row that holds a copy of
  // a group would otherwise count as a group.
  std::vector<FoundGroup> groups;
};

// Works also if the header is damaged. A group with another epoch than the header is left out: it was
// there before the file got this header. kDamaged: the header is whole, but the file belongs to
// another database, has another number, or needs a newer program.
Result<LogRemains> find_remains(File& file, uint64_t number, const Identity& identity);

// Reads one of these groups and checks it again. Any difference is kDamaged.
Result<Bytes> read_group(File& file, uint64_t number, const Identity& identity, const FoundGroup& group);

// The database that wrote this log, if the header has a right checksum.
std::optional<Id16> database_id_of_log(File& file);

}  // namespace vw::wal
