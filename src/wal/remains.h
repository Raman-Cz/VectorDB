// What is left of damaged log files. Only salvage uses this: a normal open refuses such a log.
// Promise: each group that this part returns has a right checksum and a right proof for its place. So
// bytes that a client has stored are never taken for a group, whatever is damaged around them. The
// time grows with the size of the files only, and nothing is written.
// Design: docs/DESIGN.md sections 5 and 12, and D32 in docs/DECISIONS.md.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "wal/scan.h"
#include "wal/wal.h"

namespace vw::wal {

struct LogRemains {
  uint64_t number = 0;         // of the file
  bool has_header = false;
  std::string header_problem;  // if there is no usable header
  uint64_t first_group = 0;    // from the header
  bool too_long = false;       // the file is longer than kMaxLogSize, and the rest was not read
  uint64_t used = 0;           // bytes of the file without the zeros at the end, at most kMaxLogSize
  std::vector<FoundGroup> groups;  // by position; none starts inside of another one
};

// What the header says about its database, if its checksum is right.
std::optional<Identity> identity_of_log(File& file);

// Works also if the header is damaged. A group with another epoch than the header is left out: it was
// there before the file got this header.
// kDamaged: the header is whole, but the file belongs to another database, has another number, or
// needs a newer program.
Result<LogRemains> find_remains(File& file, uint64_t number, const Identity& identity);

// An open drops the torn end of a log, and then a later log gives the numbers of the dropped groups to
// new ones. Removes the dropped groups whose numbers came again. `logs` has all logs, by rising number.
void remove_dropped_groups(std::vector<LogRemains>& logs);

// The number of blocks that look like the start of a group. For the report, if no secret is left.
Result<uint64_t> count_possible_groups(File& file);

// Reads one of these groups and checks it again. Any difference is kDamaged.
Result<Bytes> read_group(File& file, uint64_t number, const Identity& identity, const FoundGroup& group);

}  // namespace vw::wal
