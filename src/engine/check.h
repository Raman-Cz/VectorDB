// The full check of a database that is open.
// Promise: check_files() reads every byte of every file on hold, and it never writes. The first
// fault is kDamaged, or kIoError if a file cannot be read. The message names the file.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <memory>

#include "engine/file_hold.h"
#include "engine/segment.h"
#include "engine/shared.h"

namespace vw {

// Writes, flushes and merges may run at the same time: they do not change files on hold.
// A damaged graph is a fault here, although an open only builds it again.
Status check_files(Shared& shared, const FileHold& hold);

// One graph file: its bytes, and whether it fits the vectors. After a success, `segment` has the
// graph. If `segment` is null or `field` was dropped, there are no vectors, and only the bytes count.
Status check_graph_file(const Shared& shared, std::shared_ptr<Segment>& segment, const store::Schema& schema, uint32_t field, uint64_t number);

}  // namespace vw
