// What is left of damaged log files. Only salvage uses this: a normal open refuses such a log.
// Promise: each group that this part returns has passed its checksum. If the secret is known, it has
// also passed its proof. If not, it fits the groups around it, see choose_groups(). Every group that
// is not returned is listed. The time grows with the size of the files only, and nothing is written.
// Design: docs/DESIGN.md sections 5 and 12.
//
// Why a checksum is not enough without the secret: a client can store a text that looks like a log
// group. While the real group around it is good, the text is inside of it. After damage to the real
// group, only the text is left, and it has a right checksum.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "wal/scan.h"
#include "wal/wal.h"

namespace vw::wal {

struct LeftOut {
  FoundGroup group;
  std::string reason;
};

struct LogRemains {
  uint64_t number = 0;         // of the file
  bool has_header = false;
  std::string header_problem;  // if there is no usable header
  uint64_t epoch = 0;          // these two come from the header
  uint64_t first_group = 0;
  uint64_t size = 0;           // of the file, but at most kMaxLogSize
  uint64_t used = 0;           // without the zeros at the end
  std::vector<FoundGroup> groups;  // by position; none starts inside of another one
  std::vector<LeftOut> left_out;
};

// Works also if the header is damaged. A group with another epoch than the header is left out: it was
// there before the file got this header. Without the secret, a group is also left out if it starts
// inside of the range that a damaged group claims.
// kDamaged: the header is whole, but the file belongs to another database, has another number, or
// needs a newer program.
Result<LogRemains> find_remains(File& file, uint64_t number, const Identity& identity);

// Moves each group that cannot be trusted to `left_out`. `logs` has all logs, by rising number.
// In both cases, a group goes away if a later log says that it starts with this number or a lower
// one: the open that wrote the later log had dropped the group.
// Without the secret, these rules hold too. "The next group" means the next number and the next seq.
// - A group that starts where the one before it ends must be the next group. This place is a proof: a
//   text of a client never starts there.
// - After a damaged part, at least one group is missing, and at most one for each damaged block.
// - All groups of one file have the same epoch.
// - If two groups exclude each other, the one in the longer chain of groups counts, and then the
//   later one.
// - If no group and no header comes before the damaged part, nothing after it counts.
// Limit: if several groups in a row are destroyed, or the last one, a client who knew the epoch and
// the next numbers can still have made a group that fits. Only the secret can tell.
void choose_groups(std::vector<LogRemains>& logs, bool knows_secret);

// Reads one of these groups and checks it again. Any difference is kDamaged.
Result<Bytes> read_group(File& file, uint64_t number, const Identity& identity, const FoundGroup& group);

// The database that wrote this log, if the header has a right checksum.
std::optional<Id16> database_id_of_log(File& file);

}  // namespace vw::wal
