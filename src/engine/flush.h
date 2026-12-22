// From sealed memtables to segment files.
// Promise: this part writes only new files and changes nothing else. A file counts only after the
// committer has published it.
// Design: docs/DESIGN.md sections 4 (full disk), 6 and 8.
#pragma once

#include <memory>
#include <vector>

#include "engine/state.h"

namespace vw {

// Writes one segment with these rows, syncs it and opens it. `schema` is the one of the seq at
// which the rows were picked.
// kResourceExhausted: the disk is full. The file was deleted, and the engine goes on.
// After any other error the engine has stopped writing.
Result<LiveSegment> write_new_segment(Shared& shared, const store::Schema& schema, const std::vector<Pick>& picks);

// Writes the rows that are visible at the seq of the seal, one collection after the other. The
// errors are those of write_new_segment. No file of this flush is left after kResourceExhausted.
Result<FlushResult> build_flush(Shared& shared, std::shared_ptr<const SealedSet> sealed);

// Deletes files that no manifest has ever listed. Does nothing after the engine has stopped writing.
void delete_new_files(Shared& shared, const std::vector<uint64_t>& segments);

}  // namespace vw
