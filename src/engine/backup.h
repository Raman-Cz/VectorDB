// Copies the files on hold to a new folder.
// Promise: after ok, the target is safe, was opened once and passed the full check, and it holds the
// state at FileHold::seq(). A fault in the target never touches the health of the source.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <memory>
#include <string>

#include "engine/file_hold.h"
#include "engine/shared.h"

namespace vw {

// The hold ends when the copy is complete. The check of the copy does not need it.
Status backup_files(Shared& shared, std::shared_ptr<const FileHold> hold, const std::string& target);

}  // namespace vw
