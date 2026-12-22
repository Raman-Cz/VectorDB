// The full check of a database that is open.
// Promise: check_files() reads every byte of every file on hold, and it never writes. The first
// fault is kDamaged, or kIoError if a file cannot be read. The message names the file.
// Design: docs/DESIGN.md section 12.
#pragma once

#include "engine/file_hold.h"
#include "engine/shared.h"

namespace vw {

// Writes, flushes and merges may run at the same time: they do not change files on hold.
// A damaged graph is a fault here, although an open only builds it again.
Status check_files(Shared& shared, const FileHold& hold);

}  // namespace vw
