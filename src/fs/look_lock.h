// A lock for somebody who only reads a folder, such as salvage.
// Promise: it changes nothing on the disk. It keeps an owner away, and an owner keeps it away.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "fs/fs.h"

namespace vw {

// Fs::lock() knows this note and does not write it. Any other note, also an empty one, asks for the
// lock of an owner.
inline constexpr std::string_view kLookNote = "only look, change nothing";

// kNotFound: there is no LOCK file, so the folder has no owner. kLocked: somebody has it open.
inline Result<std::unique_ptr<FolderLock>> look_lock(Fs& fs, const std::string& folder) {
  return fs.lock(folder, std::string(kLookNote));
}

}  // namespace vw
