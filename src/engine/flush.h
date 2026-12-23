// From sealed memtables to segment files.
// Promise: this part writes only new files and changes nothing else. A file counts only after the
// committer has published it.
// Design: docs/DESIGN.md sections 4 (full disk), 6 and 8.
#pragma once

#include <memory>
#include <vector>

#include "engine/state.h"

namespace vw {

// Writes one segment with this new file number and these rows, syncs it and opens it. `schema` is
// the one of the seq at which the rows were picked.
// kResourceExhausted: the disk or the memory is full, or the file cannot be created, for example
// because of too many open files. The file is in Shared::unused, and the engine goes on.
// After a failed write or sync, the engine has stopped writing (Health). After any other error, for
// example a failed read, it goes on, and the call can be tried again.
Result<LiveSegment> write_new_segment(Shared& shared, const store::Schema& schema, uint64_t number, const std::vector<Pick>& picks);

// Writes the rows that are visible at the seq of the seal, one collection after the other. The
// errors are those of write_new_segment. After an error, all its files are in Shared::unused. The
// files of a good result are in Shared::in_flush until the publish or discard().
Result<FlushResult> build_flush(Shared& shared, std::shared_ptr<const SealedSet> sealed);

// Puts the files of a flush that will not be published into Shared::unused.
void discard(Shared& shared, const FlushResult& flush);
// They are not in Shared::in_flush any more.
void leave_flush(Shared& shared, const FlushResult& flush);

// Deletes the files of Shared::unused and syncs the folder. A file that is on hold, or that the disk
// does not delete, stays in the list, and this is not an error. A failed sync ends the writing. Only
// the thread of the committer calls it.
Status delete_unused(Shared& shared);

}  // namespace vw
