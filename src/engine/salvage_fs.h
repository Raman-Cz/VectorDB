// The disk as salvage sees it: nothing can be written, and a bad block does not stop a read.
// Promise: a read that fails is tried again block by block. A block that stays unreadable gives
// zeros. The checksums above then fail for these bytes only, so they are lost and never believed.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <memory>
#include <string>

#include "engine/read_only_fs.h"

namespace vw {

class SalvageFs final : public ReadOnlyFs {
 public:
  using ReadOnlyFs::ReadOnlyFs;
  Result<std::unique_ptr<File>> open_read(const std::string& path) override;
};

}  // namespace vw
